#!/usr/bin/env python3
"""j7_nudge.py against a simulated stalled DSP (no OpenOCD, no pedal): it refuses anything but the known stall, and
on the stall makes exactly the RAM changes it should. The vector table here is made up; its fingerprint is swapped in."""
import hashlib, struct, sys, os, tempfile, unittest
sys.path.insert(0, os.path.dirname(__file__))
import j7_nudge as j


class FakeDSP:
    def __init__(self):
        self.mem = {}
        self.regs = {"pc": 0x2000087C, "msp": j.STALL_MSP, "lr": j.STALL_LR, "r0": j.STALL_R0, "r1": 0}
        self.table = [0x20003260] + [0x20000013 + 2 * i for i in range(1, 128)]
        for i, w in enumerate(self.table): self.mem[4 * i] = w
        self.mem[j.STALL_MSP] = 12; self.mem[j.VTOR] = 0; self.mem[j.TICK_PTR] = j.TICK
        self.mem[j.TICK] = 0; self.mem[j.WRONG] = 0x12F; self.mem[j.DHCSR] = 0
        for i, h in enumerate((0x480A, 0x6801, 0x1C49, 0x6001, 0x4770)): self.mem[("h", j.HELPER + 2 * i)] = h
        self.halted = False; self.log = []

    def cmd(self, text):
        self.log.append(text)
        if text.startswith("halt"): self.halted = True
        if text == "resume":
            self.halted = False
            if self.mem[j.VTOR] == j.TABLE_COPY and self.mem.get(j.TABLE_COPY + 4 * j.SYSTICK) == j.HELPER | 1:
                self.mem[j.TICK] += 40                     # the timer counts in the right place now
        return ""

    def read32(self, a, n=1): return [self.mem.get(a + 4 * i, 0) for i in range(n)]
    def read16(self, a, n=1): return [self.mem.get(("h", a + 2 * i), 0) for i in range(n)]
    def write32(self, a, ws):
        for i, w in enumerate(ws): self.mem[a + 4 * i] = w
    def reg(self, n): return self.regs[n]


class Test(unittest.TestCase):
    def setUp(self):
        self.dsp = FakeDSP()
        self.saved = j.TABLE_SHA
        j.TABLE_SHA = hashlib.sha256(struct.pack("<64I", *self.dsp.table[:64])).hexdigest()

    def tearDown(self): j.TABLE_SHA = self.saved

    def test_nudge_on_the_known_stall(self):
        self.assertEqual(j.cmd_nudge(self.dsp), 0)
        m = self.dsp.mem
        self.assertEqual(m[j.VTOR], j.TABLE_COPY)
        copy = [m[j.TABLE_COPY + 4 * i] for i in range(128)]
        want = list(self.dsp.table); want[j.SYSTICK] = j.HELPER | 1
        self.assertEqual(copy, want)
        self.assertEqual(m[j.WRONG], 2)
        self.assertGreater(m[j.TICK], 0)
        self.assertFalse(self.dsp.halted)

    def refused(self, change):
        change(self.dsp)
        before = dict(self.dsp.mem)
        with self.assertRaises(j.Problem): j.cmd_nudge(self.dsp)
        self.assertEqual(self.dsp.mem, before)          # nothing written
        self.assertFalse(self.dsp.halted)              # running again

    def test_refuses_a_running_pedal(self): self.refused(lambda d: d.regs.update(pc=0x00001234))
    def test_refuses_when_the_timer_counts(self): self.refused(lambda d: d.regs.update(r1=5))
    def test_refuses_a_second_nudge(self): self.refused(lambda d: d.mem.update({j.VTOR: j.TABLE_COPY}))
    def test_refuses_another_table(self): self.refused(lambda d: d.mem.update({4: 0xDB9}))
    def test_refuses_another_helper(self): self.refused(lambda d: d.mem.update({("h", j.HELPER): 0}))

    def test_refuses_when_already_halted(self):
        self.dsp.mem[j.DHCSR] = 0x20000
        with self.assertRaises(j.Problem): j.cmd_nudge(self.dsp)
        self.assertEqual(self.dsp.mem[j.VTOR], 0)

    def test_check_reads_only(self):
        before = dict(self.dsp.mem)
        self.assertEqual(j.cmd_check(self.dsp), 0)
        self.assertEqual(self.dsp.mem, before)
        self.dsp.regs["pc"] = 0x1000
        self.assertEqual(j.cmd_check(self.dsp), 1)

    # garyservin (OpenGP5 #6): during the stall, the debugger's reads of the table come back with bit 7 of each
    # word's low byte cleared. A clean copy saved while the pedal runs normally gets through.
    def damage(self):
        for i in range(128): self.dsp.mem[4 * i] = self.dsp.table[i] & ~0x80
        self.assertNotEqual(self.dsp.read32(0, 128), self.dsp.table)

    def test_damaged_read_without_a_saved_copy_is_refused(self):
        self.refused(lambda d: self.damage())

    def test_damaged_read_with_the_saved_copy(self):
        self.damage()
        self.assertEqual(j.cmd_check(self.dsp, list(self.dsp.table)), 0)
        self.assertEqual(j.cmd_nudge(self.dsp, list(self.dsp.table)), 0)
        copy = [self.dsp.mem[j.TABLE_COPY + 4 * i] for i in range(128)]
        want = list(self.dsp.table); want[j.SYSTICK] = j.HELPER | 1
        self.assertEqual(copy, want)                    # the clean table, not the damaged read

    def test_saved_copy_does_not_hide_another_updater(self):
        self.damage(); saved = list(self.dsp.table)
        self.dsp.mem[4 * 7] = 0x20000999              # more than the read fault
        before = dict(self.dsp.mem)
        with self.assertRaises(j.Problem): j.cmd_nudge(self.dsp, saved)
        self.assertEqual(self.dsp.mem, before)

    def test_save_and_load(self):
        with tempfile.TemporaryDirectory() as d:
            path = os.path.join(d, "sub", "table.bin")
            self.assertIsNone(j.load_saved(path))
            self.assertEqual(j.cmd_save(self.dsp, path), 0)
            self.assertEqual(j.load_saved(path), self.dsp.table)
            self.damage()                              # a damaged read (in update mode) is never saved
            with self.assertRaises(j.Problem): j.cmd_save(self.dsp, path)
            self.assertEqual(j.load_saved(path), self.dsp.table)
            open(path, "wb").write(b"\0" * 12)
            with self.assertRaises(j.Problem): j.load_saved(path)

    def test_failure_messages(self):
        up = j.explain_failure("Info : SWD DPIDR 0x2ba01477\nError: ...")
        self.assertIn("0x2ba01477", up); self.assertIn("didn't power up", up)
        self.assertIn("couldn't reach", j.explain_failure("Error: unable to open ftdi device"))

    def test_adapters(self):
        self.assertEqual(j.ADAPTERS["ft232h"], "0x0403 0x6014")
        self.assertEqual(j.ADAPTERS["esp-prog"], "0x0403 0x6010")
        self.assertIn("{vid_pid}", j.OPENOCD_CFG)

    def test_st_link(self):                            # Gittalax, OpenGP5 #15
        cfg = j.openocd_cfg("st-link", 6677)
        self.assertIn("adapter driver hla", cfg); self.assertIn("transport select hla_swd", cfg)
        self.assertIn("0x0483 0x3748", cfg); self.assertIn("tcl_port 6677", cfg)
        self.assertIn("adapter driver ftdi", j.openocd_cfg("ft232h", 6666))
        self.assertIn("0x0403 0x6010", j.openocd_cfg("esp-prog", 6666))
        msg = j.explain_failure("Error: open failed", "st-link")
        self.assertIn("SWCLK", msg); self.assertNotIn("AD0", msg)

    def test_openocd_stops_answering(self):            # Guibbson, OpenGP5 #17: its own output is shown
        import socket, tempfile
        class Sock:
            def sendall(self, b): pass
            def recv(self, n): raise socket.timeout("timed out")
        o = object.__new__(j.OpenOCD)
        o.sock, o.hung = Sock(), False
        o.log = tempfile.NamedTemporaryFile("w+", suffix=".log", delete=False)
        o.log.write("Info : clock speed 100 kHz\nError: jtag status contains invalid mode value - communication failure\n"); o.log.flush()
        with self.assertRaises(j.Problem) as e: o.read32(j.TABLE_COPY, j.TABLE_WORDS)
        self.assertIn("stopped answering", str(e.exception)); self.assertIn("communication failure", str(e.exception))
        with self.assertRaises(j.Problem): o.cmd("resume")         # (no more 10 s waits once it hung)
        o.log.close(); os.unlink(o.log.name)

    def test_no_valeton_bytes(self):
        src = open(j.__file__).read()
        self.assertNotIn("0xdb9", src.lower())         # the table is read from the pedal, never written here


if __name__ == "__main__":
    unittest.main()
