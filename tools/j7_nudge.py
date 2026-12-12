#!/usr/bin/env python3
"""Get a GP-5 whose DSP updater stalls through one update, over the DSP's debug header J7 (docs/platform/j7-recovery.md).

Some GP-5s stop every firmware update at its start, Valeton's own included: the DSP's updater waits for a timer
that never moves (a flash read fault in its first moments: its timer interrupt counts in the wrong place). This
tool fixes that for one update session, in the DSP's RAM only (nothing is written to flash, a power cycle undoes it):

  1. checks that the DSP is stalled exactly there (its registers, the waiting code, the vector table's fingerprint);
  2. copies the DSP's own vector table (read from the pedal) to spare RAM with the timer entry pointed at the
     updater's own counting routine, already in RAM, and switches the DSP to that table;
  3. puts back the one word the misdirected timer had been counting in, and lets the DSP run on.

On some pedals the stall also spoils the debugger's own reads of the DSP's flash (bit 7 of a word's low byte comes back
cleared; found by garyservin), so the table read then looks like a different updater's. `save`, run once while the
pedal runs normally, keeps a clean copy on this computer; `check` and `nudge` then use that copy, and accept the
damaged read only when it differs from it in exactly that way.

Then flash an OpenGP5 firmware in the same session (gp5tool.py flash ... --sections all), start the pedal again and
run `gp5tool.py tickfix --apply`: the 4-byte fix in the DSP's updater, after which updates never stall again and J7 is
no longer needed.

  python3 tools/j7_nudge.py save       the pedal running normally: keep a clean copy of the table (reads only)
  python3 tools/j7_nudge.py check      connect over J7 and say what the DSP is doing (reads only)
  python3 tools/j7_nudge.py nudge      the fix above (the pedal in update mode, stalled)

Needs OpenOCD (0.11 or newer) and one of these wired to J7 (--openocd PATH if `openocd` isn't on the PATH):

  --adapter ft232h    (the default) an FT232H board: AD0 -> pin 3 (SWCLK), AD1 through ~470 ohm and AD2 directly
                      -> pin 4 (SWDIO), GND -> pin 1
  --adapter esp-prog  an ESP-Prog (FT2232H), the same pins
  --adapter st-link   an ST-Link V2 (clones work too): SWCLK -> pin 3, SWDIO -> pin 4 (no resistor), GND -> pin 1
                      (added by Gittalax, OpenGP5 #15)

Nothing from Valeton's firmware is in this file: the table is read from the pedal and compared with a SHA-256.
"""
import argparse, hashlib, os, re, shutil, socket, struct, subprocess, sys, tempfile, time
from pathlib import Path

OPENOCD_CFG = """
gdb_port disabled
telnet_port disabled
tcl_port {port}
adapter driver ftdi
ftdi vid_pid {vid_pid}
ftdi channel 0
ftdi layout_init 0x0008 0x0003
ftdi layout_signal SWD_EN -data 0x0000
ftdi layout_signal SWDIO_OE -data 0x0000
transport select swd
adapter speed 100
swd newdap gp5 cpu -expected-id 0x00000000
dap create gp5.dap -chain-position gp5.cpu
target create gp5.cpu cortex_m -dap gp5.dap
init
"""

# An ST-Link V2 through OpenOCD's hla driver, which drives SWDIO itself (no resistor). Both USB ids: the V2 and its
# clones (0x3748), and the newer V2-1 (0x374b). Gittalax, OpenGP5 #15, tried on a pedal.
OPENOCD_CFG_STLINK = """
gdb_port disabled
telnet_port disabled
tcl_port {port}
adapter driver hla
hla_layout stlink
hla_vid_pid 0x0483 0x3748 0x0483 0x374b
transport select hla_swd
adapter speed 100
swd newdap gp5 cpu -expected-id 0x00000000
dap create gp5.dap -chain-position gp5.cpu
target create gp5.cpu cortex_m -dap gp5.dap
init
"""

ADAPTERS = {"ft232h": "0x0403 0x6014", "esp-prog": "0x0403 0x6010",   # FTDI USB ids; the same pins (AD0..AD2)
            "st-link": None}                                          # (its ids are in OPENOCD_CFG_STLINK)
WIRING = {"ft232h": "pin 3 to AD0, pin 4 to AD1 through the resistor and to AD2, pin 1 to GND",
          "esp-prog": "pin 3 to AD0, pin 4 to AD1 through the resistor and to AD2, pin 1 to GND",
          "st-link": "pin 3 to SWCLK, pin 4 to SWDIO, pin 1 to GND"}


def openocd_cfg(adapter, port):
    """OpenOCD's setup for an adapter."""
    if adapter == "st-link": return OPENOCD_CFG_STLINK.format(port=port)
    return OPENOCD_CFG.format(port=port, vid_pid=ADAPTERS[adapter])


def explain_failure(out, adapter="ft232h"):
    """What OpenOCD's output means when it stopped before its port opened."""
    m = re.search(r"DPIDR (0x[0-9a-fA-F]+)", out)
    if m:
        return (f"the debug port answered (its ID, {m.group(1)}, was read: the wiring works), but the DSP didn't "
                "power up its debug side, so nothing else can be read. Most likely the DSP itself isn't running. "
                "Unplug the pedal, plug it in again and run `check` within a second or two; if it still fails, "
                "report it (docs/platform/j7-recovery.md, Troubleshooting) with this output.")
    driver = ("on Windows an ST-Link uses ST's own ST-Link driver" if adapter == "st-link"
              else "on Windows the adapter needs the WinUSB driver (Zadig)")
    return (f"OpenOCD couldn't reach the debug port. Check the wiring ({WIRING[adapter]}), that the adapter is "
            f"plugged in, and (Linux) the USB permissions; {driver}.")


# What the stalled updater looks like (measured on a stalling pedal, 2026-11-06; addresses, no code)
STALL_PC = (0x20000878, 0x20000880)       # the 12-tick wait, in RAM
STALL_MSP, STALL_LR, STALL_R0 = 0x20003214, 0x2000034B, 0x20000DC0
TICK = 0x20000DC0                         # the counter the wait reads
WRONG = 0x20000D40                        # where the faulty read sends the timer interrupt (a word that holds 2)
TICK_PTR = 0x2000088C                     # the wait's pointer to the counter (in RAM)
HELPER = 0x20000862                       # the updater's own 'count one tick' routine in RAM (Thumb entry +1)
TABLE_COPY = 0x20007000                   # spare RAM for the vector table (512 bytes)
VTOR, DHCSR = 0xE000ED08, 0xE000EDF0
TABLE_SHA = "dd88664ad865c2ac171a4ac26bfc939427a0abae1252e21554e9d4244cf02a4f"   # words 0..63 of the table
HELPER_SHA = "00f14affeefab4bd711ef83de8b2ab030ab97e98f7d8b1c80b68bf6a4e264265"  # the routine's 10 bytes
SYSTICK = 15                              # the timer's entry in the table
TABLE_WORDS = 128
READ_FAULT = 0x80                         # the bit the stall's read fault clears (bit 7 of a word's low byte)
SAVED_TABLE = Path.home() / ".opengp5" / "j7-vector-table.bin"   # `save` keeps the clean copy here


class Problem(Exception):
    pass


class OpenOCD:
    """OpenOCD's Tcl port: one command, one reply (each ends with 0x1a)."""

    def __init__(self, exe, port=6666, adapter="ft232h"):
        self.port = port
        self.cfg = tempfile.NamedTemporaryFile("w", suffix=".cfg", delete=False)
        self.adapter = adapter
        self.cfg.write(openocd_cfg(adapter, port)); self.cfg.close()
        # OpenOCD's own output goes to a file, so it can be shown if OpenOCD stops answering later (OpenGP5 #17)
        self.log = tempfile.NamedTemporaryFile("w+", suffix=".log", delete=False)
        self.proc = subprocess.Popen([exe, "-f", self.cfg.name], stdout=self.log, stderr=subprocess.STDOUT, text=True)
        self.sock = None
        self.hung = False
        for _ in range(50):
            if self.proc.poll() is not None:
                out = self.output()
                raise Problem("OpenOCD stopped:\n" + out.strip() + "\n\n" + explain_failure(out, self.adapter))
            try:
                self.sock = socket.create_connection(("127.0.0.1", port), timeout=1); break
            except OSError:
                time.sleep(0.2)
        if not self.sock:
            self.close(); raise Problem("OpenOCD didn't open its port")
        self.sock.settimeout(10)

    def output(self, last=40):
        """the last lines OpenOCD printed"""
        try:
            with open(self.log.name, errors="replace") as f: lines = f.read().splitlines()
        except OSError:
            return ""
        return "\n".join(lines[-last:])

    def cmd(self, text):
        if self.hung: raise Problem("OpenOCD isn't answering")
        try:
            self.sock.sendall(text.encode() + b"\x1a")
            buf = b""
            while not buf.endswith(b"\x1a"):
                part = self.sock.recv(4096)
                if not part: raise Problem("OpenOCD closed the connection:\n" + self.output())
                buf += part
        except (socket.timeout, TimeoutError, ConnectionError) as e:
            self.hung = True
            raise Problem(f"OpenOCD stopped answering (`{text.split()[0]}`: {e or 'timed out'}). Its last lines, "
                          "please include them in a report:\n" + (self.output() or "(it printed nothing)") +
                          "\n\nUnplug the pedal to start again: everything nudge changes is in its RAM, so that undoes it.") from None
        return buf[:-1].decode(errors="replace")

    def read32(self, addr, n=1):
        r = self.cmd(f"read_memory {addr:#x} 32 {n}").split()
        if len(r) != n: raise Problem(f"read at {addr:#010x} failed: {' '.join(r)[:200]}")
        return [int(x, 0) for x in r]

    def read16(self, addr, n=1):
        r = self.cmd(f"read_memory {addr:#x} 16 {n}").split()
        if len(r) != n: raise Problem(f"read at {addr:#010x} failed: {' '.join(r)[:200]}")
        return [int(x, 0) for x in r]

    def write32(self, addr, words):
        self.cmd(f"write_memory {addr:#x} 32 {{{' '.join(hex(w) for w in words)}}}")

    def reg(self, name):
        r = self.cmd(f"reg {name}")
        m = re.search(r"0x[0-9a-fA-F]+", r)
        if not m: raise Problem(f"can't read register {name}: {r[:200]}")
        return int(m.group(0), 16)

    def close(self):
        try:
            if self.sock: self.cmd("shutdown")
        except Exception:
            pass
        try:
            self.proc.wait(timeout=5)
        except Exception:
            self.proc.kill()
        for f in (self.cfg, self.log):
            try: f.close(); os.unlink(f.name)
            except OSError: pass


def table_ok(words): return hashlib.sha256(struct.pack("<64I", *words[:64])).hexdigest() == TABLE_SHA


def only_read_fault(read, clean):
    """True if every word read equals the clean one, or the clean one with the read fault's bit cleared."""
    return len(read) == len(clean) and all(r == c or r == c & ~READ_FAULT for r, c in zip(read, clean))


def load_saved(path):
    """The clean table `save` kept, or None if there's none. Raises Problem if it's there but unusable."""
    try: data = Path(path).read_bytes()
    except FileNotFoundError: return None
    if len(data) != 4 * TABLE_WORDS: raise Problem(f"{path} isn't a saved table (wrong size): delete it and run save again")
    words = list(struct.unpack(f"<{TABLE_WORDS}I", data))
    if not table_ok(words): raise Problem(f"{path} isn't the table this was made for: delete it and run save again")
    return words


NO_SAVED_HINT = ("If everything else matches the known stall, the stall may be spoiling the debugger's reads too: "
                 "start the pedal normally, run `j7_nudge.py save`, then put it in update mode and try again.")


def stalled_state(ocd, saved=None):
    """Halt and read what decides it. Returns (regs dict, list of problems, the table to copy). Leaves the DSP halted.
    saved: the clean table from `save`, or None."""
    ocd.cmd("halt 1000")
    regs = {r: ocd.reg(r) for r in ("pc", "msp", "lr", "r0", "r1")}
    bad = []
    if not STALL_PC[0] <= regs["pc"] <= STALL_PC[1]: bad.append(f"pc {regs['pc']:#010x} isn't in the updater's wait")
    if regs["msp"] != STALL_MSP: bad.append(f"stack {regs['msp']:#010x}")
    if regs["lr"] != STALL_LR: bad.append(f"return address {regs['lr']:#010x}")
    if regs["r0"] != STALL_R0: bad.append(f"r0 {regs['r0']:#010x} (the counter it waits on)")
    if regs["r1"] != 0: bad.append(f"r1 {regs['r1']:#x} (ticks so far: not 0, so the timer does count)")
    if bad: return regs, bad, None
    if ocd.read32(STALL_MSP)[0] != 12: bad.append("the wait isn't the 12-tick one")
    if ocd.read32(VTOR)[0] != 0: bad.append("the vector table was already moved (nudged before?)")
    if ocd.read32(TICK_PTR)[0] != TICK: bad.append("the wait's counter pointer is different")
    helper = struct.pack("<5H", *ocd.read16(HELPER, 5))
    if hashlib.sha256(helper).hexdigest() != HELPER_SHA: bad.append("the counting routine in RAM is different")
    live = ocd.read32(0, TABLE_WORDS)
    table = live
    if saved is not None:
        if not only_read_fault(live, saved):
            bad.append("the DSP's vector table differs from the saved copy by more than the stall's read fault")
        table = saved
    elif not table_ok(live):
        bad.append("the DSP's vector table isn't the one this was made for (a different updater, or a damaged "
                   "read: see below)")
    return regs, bad, table


def cmd_save(ocd, path=SAVED_TABLE):
    """The pedal running normally: read the table twice, check it, keep it. Reads only."""
    a, b = ocd.read32(0, TABLE_WORDS), ocd.read32(0, TABLE_WORDS)
    if a != b: raise Problem("two reads of the table differ: is the pedal running normally (not in update mode)?")
    if not table_ok(a):
        raise Problem("the DSP's vector table isn't the one this was made for. Run save with the pedal started "
                      "normally (not in update mode); if it still says this, the updater is a different one: report it.")
    path = Path(path); path.parent.mkdir(parents=True, exist_ok=True)
    path.write_bytes(struct.pack(f"<{TABLE_WORDS}I", *a))
    print(f"Saved a clean copy of the DSP's vector table: {path}")
    print("Now put the pedal in update mode, let a flash stall, and run check, then nudge.")
    return 0


def cmd_check(ocd, saved=None):
    info = ocd.cmd("dap info").strip().splitlines()
    print("connected over J7: " + (info[0] if info else "(no DAP info)"))
    regs, bad, _ = stalled_state(ocd, saved)
    print("registers: " + ", ".join(f"{k} {v:#010x}" for k, v in regs.items()))
    ocd.cmd("resume")
    if bad:
        print("Not the updater stall this fixes:\n  - " + "\n  - ".join(bad))
        print("(Normal when the pedal is running normally, or after `gp5tool.py tickfix --apply`.)")
        if saved is None and any("vector table" in b for b in bad): print(NO_SAVED_HINT)
        return 1
    print("The DSP's updater is stalled the known way: `j7_nudge.py nudge` gets it through this session." +
          (" (Using the saved copy of the table.)" if saved is not None else ""))
    return 0


def cmd_nudge(ocd, saved=None):
    if ocd.read32(DHCSR)[0] & 0x20000:
        raise Problem("the DSP was already halted (another debugger?): stop it and try again")
    regs, bad, table = stalled_state(ocd, saved)
    if bad:
        ocd.cmd("resume")
        hint = "\n" + NO_SAVED_HINT if saved is None and any("vector table" in b for b in bad) else ""
        raise Problem("refusing, nothing changed: this isn't the known stall:\n  - " + "\n  - ".join(bad) +
                      "\nIs the pedal in update mode (hold the foot switch and PARA while plugging it in) and has "
                      "nothing been nudged since it started?" + hint)
    saved_copy = ocd.read32(TABLE_COPY, TABLE_WORDS)
    saved_wrong = ocd.read32(WRONG)[0]
    table = list(table)
    table[SYSTICK] = HELPER | 1
    try:
        ocd.write32(TABLE_COPY, table)
        if ocd.read32(TABLE_COPY, TABLE_WORDS) != table: raise Problem("the table copy didn't read back")
        ocd.write32(VTOR, [TABLE_COPY])
        if ocd.read32(VTOR)[0] != TABLE_COPY: raise Problem("the DSP didn't take the new table")
        ocd.write32(WRONG, [2])
    except Exception:
        try:                                                    # put everything back (not if OpenOCD hung)
            ocd.write32(VTOR, [0]); ocd.write32(WRONG, [saved_wrong]); ocd.write32(TABLE_COPY, saved_copy)
            ocd.cmd("resume")
        except Problem:
            pass
        raise
    ocd.cmd("resume")
    time.sleep(0.3)
    t = ocd.read32(TICK)[0]
    if t == 0: raise Problem("the timer still doesn't count after the change: power-cycle the pedal and try again")
    print(f"Done: the updater's timer counts again ({t} ticks so far). Now, without unplugging the pedal:")
    print("  python3 tools/gp5tool.py flash <an OpenGP5 firmware .bin> --sections all")
    print("then unplug it, plug it in, and: python3 tools/gp5tool.py tickfix --apply")
    return 0


def main(argv=None):
    ap = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    ap.add_argument("what", choices=["save", "check", "nudge"])
    ap.add_argument("--openocd", default=shutil.which("openocd") or "openocd")
    ap.add_argument("--port", type=int, default=6666)
    ap.add_argument("--adapter", choices=sorted(ADAPTERS), default="ft232h")
    ap.add_argument("--table", default=str(SAVED_TABLE), help="where save keeps the clean table (default: %(default)s)")
    a = ap.parse_args(argv)
    ocd = None
    try:
        saved = None if a.what == "save" else load_saved(a.table)
        ocd = OpenOCD(a.openocd, a.port, a.adapter)
        if a.what == "save": return cmd_save(ocd, a.table)
        return cmd_check(ocd, saved) if a.what == "check" else cmd_nudge(ocd, saved)
    except FileNotFoundError:
        print("OpenOCD isn't installed (or give its path with --openocd): see docs/platform/j7-recovery.md"); return 2
    except Problem as e:
        print(f"ERROR: {e}"); return 1
    finally:
        if ocd: ocd.close()


if __name__ == "__main__":
    sys.exit(main())
