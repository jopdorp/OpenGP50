#!/usr/bin/env python3
"""Record what the GP-50's DSP hears or plays, through the open firmware's debug capture (7E 1D..1F, Linux).

  gp50_capture.py --source tone --freq 440 --level -12 --tap out --seconds 1 --out tone.wav
  gp50_capture.py --source di --di strat.wav --di-start 3.2 --tap out --seconds 0.5 --out di.wav
  gp50_capture.py --source adc --tap adc --shift 8 --seconds 1 --out floor.wav

The source (a looped tone, or a DI snippet: 16-bit mono WAV at 44.1 kHz) is uploaded into the DSP's RAM and plays in
place of the ADC while the capture runs; adc leaves the ADC in. The tap is the DSP's output (what goes to the DAC,
before the codec and the analog stage) or its ADC input. --shift raises the recording by 6.02 dB a step (the samples are
the top 16 bits otherwise). Source and recording share ~61,000 samples of DSP RAM. Nothing here writes flash.
"""
import argparse
import math
import struct
import sys
import time
import wave

import numpy as np

import gp50_flash as flash
import gp50_session
from gp5tool import Problem
from gp5_proto import CLASS_CMD, build_sysex, parse_sysex

RATE = 44100


def ask(link, payload, timeout=1.0):
    """7E 1x request -> (status, the DSP's reply fields after [cmd][len])"""
    link.flush()
    link.send(build_sysex(CLASS_CMD, 0, bytes(payload)))
    end = time.monotonic() + timeout
    while (raw := link.recv(max(0.0, end - time.monotonic()))) is not None:
        cls, _, _, pl, valid = parse_sysex(raw)
        if valid and cls == CLASS_CMD and pl[:2] == bytes(payload[:2]) and len(pl) >= 4:
            return pl[2], pl[8:4 + pl[3]]
    raise Problem(f"no reply to {bytes(payload[:2]).hex(' ')}")


def source(a):
    if a.source == "tone":
        cycles = max(1, round(a.freq * 0.05))                 # ~50 ms of whole cycles: it loops without a seam
        n = round(cycles * RATE / a.freq)
        x = 10 ** (a.level / 20) * np.sin(2 * np.pi * cycles * np.arange(n) / n)
        print(f"tone {cycles * RATE / n:.3f} Hz at {a.level} dBFS, {n} samples looped")
        return np.round(x * 32767).astype("<i2")
    if a.source == "di":
        with wave.open(a.di) as w:
            if (w.getnchannels(), w.getsampwidth(), w.getframerate()) != (1, 2, RATE):
                sys.exit("--di needs a 16-bit mono WAV at 44.1 kHz")
            w.setpos(round(a.di_start * RATE))
            return np.frombuffer(w.readframes(round(a.di_seconds * RATE)), "<i2")
    return np.zeros(0, "<i2")


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--source", choices=("tone", "di", "adc"), default="tone")
    ap.add_argument("--tap", choices=("out", "adc"), default="out")
    ap.add_argument("--seconds", type=float, default=1.0)
    ap.add_argument("--freq", type=float, default=440.0)
    ap.add_argument("--level", type=float, default=-12.0, help="tone level, dBFS")
    ap.add_argument("--di")
    ap.add_argument("--di-start", type=float, default=0.0)
    ap.add_argument("--di-seconds", type=float, default=0.5)
    ap.add_argument("--shift", type=int, default=0, choices=range(17))
    ap.add_argument("--out", required=True)
    a = ap.parse_args()
    src = source(a)
    rec = round(a.seconds * RATE)
    found = flash.endpoints(flash.OPEN_USB)
    if len(found) != 1:
        sys.exit(f"expected exactly one GP-50 running the open firmware, found {len(found)}")
    link = flash.RawMidi(found[0], flash.OPEN_USB)
    try:
        raw = src.tobytes()
        for at in range(0, len(src), 28):
            st, _ = ask(link, [0x7E, 0x1F, *struct.pack("<I", at), *raw[2 * at:2 * at + 56]])
            if st != 0x14: raise Problem(f"source upload at {at}: status {st:#x}")
        st, r = ask(link, [0x7E, 0x1D, *struct.pack("<IIII", len(src), rec, a.tap == "adc", a.shift)])
        if st != 1 or len(r) < 8 or not r[0]:
            raise Problem(f"capture refused (status {st:#x}; room {struct.unpack_from('<I', r, 4)[0] if len(r) >= 8 else '?'} samples)")
        time.sleep(a.seconds + 0.1)
        out = bytearray()
        while len(out) < 2 * rec:
            st, r = ask(link, [0x7E, 0x1E, *struct.pack("<I", len(out) // 2)])
            if st != 1 or len(r) < 8: raise Problem(f"capture read at {len(out) // 2}: status {st:#x}")
            done, total = struct.unpack_from("<II", r)
            if total != rec: raise Problem("the capture was restarted by someone else")
            if len(r) == 8: time.sleep(0.05)
            out += r[8:]
    finally:
        link.close()
    with wave.open(a.out, "wb") as w:
        w.setnchannels(1); w.setsampwidth(2); w.setframerate(RATE); w.writeframes(bytes(out))
    x = np.frombuffer(bytes(out), "<i2").astype(float) / 32768
    db = lambda v: 20 * math.log10(max(v, 1e-12)) - 6.0206 * a.shift
    print(f"{a.out}: {rec} samples, {a.tap} tap, peak {db(np.abs(x).max()):.1f} dBFS, rms {db(np.sqrt(np.mean(x * x))):.1f} dBFS"
          + (f" (WAV raised by {6.02 * a.shift:.1f} dB)" if a.shift else ""))


if __name__ == "__main__":
    try:
        gp50_session.hardware(main)
    except Problem as e:
        sys.exit(str(e))
