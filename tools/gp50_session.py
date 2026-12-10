#!/usr/bin/env python3
"""gp50_session.py begin <owner> [--wait | --take-stale] | end | recover: one owner at a time for the GP-50 rig.

begin takes ~/.cache/gp50-pedal.lock with flock and hands it to a holder process that keeps it until `end`, then prints
`export GP50_SESSION=<token>`. Every hardware command (iterate.py, gp50_flash.py, gp5_link.py, hw.py) runs only with
that token, logs its own line to hw-log.md, and a failed flash or a scan that does not find exactly one GP-50 marks
the session failed: from then on only `recover` (one restore of the image in good-image) continues. `end` asks the
app for its status and writes "pedal free" only if it answers; otherwise the pedal stays held. A restore is `recover`
too (the image named in good-image, never one typed by hand), and no command flashes an image listed in
images/WITHDRAWN (lines "<sha256 prefix> <name>")."""
import fcntl, hashlib, json, os, secrets, subprocess, sys, time
from pathlib import Path

RIG = Path(os.environ.get("GP50_RIG", "~/Documents/livewdf-power-profile-data/gp50-rig-2026-12-08")).expanduser()
LOCK = Path(os.environ.get("GP50_LOCK", "~/.cache/gp50-pedal.lock")).expanduser()
OWNER = LOCK.with_suffix(".owner")


def log(line):
    with open(RIG / "hw-log.md", "a") as f:
        f.write(f"- {time.strftime('%H:%M:%S')} {line}\n")


def owner():
    return json.loads(OWNER.read_text()) if OWNER.exists() else None


def save(o):
    OWNER.write_text(json.dumps(o))


def alive(pid):
    return Path(f"/proc/{pid}").exists()


def who(o):
    if o is None:
        return "a session that is starting"
    age = (time.time() - o["start"]) / 60
    return f"{o['owner']} (pid {o['pid']}, {age:.0f} min, {o['state']}{': ' + o['reason'] if o['reason'] else ''})"


def scan():
    """The GP-50s on USB, from sysfs only: nothing is sent."""
    import gp50_flash as flash
    return [(kind, e) for kind, ident in (("app", flash.OPEN_USB), ("loader", flash.LOADER_USB), ("stock", flash.STOCK_USB))
            for e in flash.endpoints(ident)]


def app_answers():
    import gp50_flash as flash
    found = scan()
    if [k for k, _ in found] != ["app"]:
        return None
    link = flash.RawMidi(found[0][1], flash.OPEN_USB)
    try:
        return flash.app_status(link, flash.Timing.reply)
    finally:
        link.close()


def sha(path):
    return hashlib.sha256(Path(path).read_bytes()).hexdigest()[:12]


def begin(name, wait=False, take_stale=False):
    LOCK.parent.mkdir(parents=True, exist_ok=True)
    fd = os.open(LOCK, os.O_RDWR | os.O_CREAT, 0o644)
    try:
        try:
            fcntl.flock(fd, fcntl.LOCK_EX | (0 if wait else fcntl.LOCK_NB))
        except BlockingIOError:
            sys.exit(f"pedal owned by {who(owner())}")
        state = "ok"
        if (o := owner()) is not None:
            if not take_stale:
                sys.exit(f"pedal stale, last owner {who(o)}: gp50_session.py begin {name} --take-stale")
            found = scan()
            if not found:
                sys.exit("--take-stale: found 0 GP-50 on USB, the pedal needs hands")
            state = "ok" if [k for k, _ in found] == ["app"] else "failed"
        holder = subprocess.Popen(["sleep", "infinity"], pass_fds=(fd,), start_new_session=True,
                                  stdin=subprocess.DEVNULL, stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
    finally:
        os.close(fd)
    token = secrets.token_hex(8)
    save(dict(owner=name, pid=holder.pid, start=time.time(), token=token, state=state,
              reason="" if state == "ok" else "taken stale, not on the app", flashed=None))
    log(f"{name}: begin, pedal taken (holder pid {holder.pid}, {state})")
    return token


def mine():
    o = owner()
    if not o or o["token"] != os.environ.get("GP50_SESSION") or not alive(o["pid"]):
        sys.exit(f"pedal not yours: {who(o) if o else 'no session'}; start one with gp50_session.py begin <name>")
    return o


def hardware(fn, image=None, flash=None):
    """Run fn() as one hardware command of this session; returns its exit code."""
    o = mine()
    if o["state"] != "ok":
        sys.exit(f"session {who(o)}: only gp50_session.py recover continues")
    flash = image is not None if flash is None else flash
    command = " ".join([Path(sys.argv[0]).name, *sys.argv[1:]]) + (f" (sha256 {sha(image)})" if image else "")
    withdrawn = RIG / "images" / "WITHDRAWN"
    if image and withdrawn.exists() and any(l.split() and sha(image).startswith(l.split()[0][:12])
                                            for l in withdrawn.read_text().splitlines()):
        log(f"{o['owner']}: {command}: REFUSED, a withdrawn image (images/WITHDRAWN)")
        sys.exit(f"{image} is withdrawn (images/WITHDRAWN): not flashed")
    if len(found := scan()) != 1:
        o.update(state="failed", reason=f"found {len(found)} GP-50 on USB")
        save(o)
        log(f"{o['owner']}: {command}: REFUSED, found {len(found)} GP-50 on USB; session failed")
        sys.exit(f"found {len(found)} GP-50 on USB: session failed, only gp50_session.py recover continues")
    last, out, err = [""], sys.stdout, sys.stderr

    class Tee:
        def __init__(self, to):
            self.to = to

        def write(self, s):
            last[0] = (s.strip().splitlines() or last)[-1]
            return self.to.write(s)

        def __getattr__(self, name):
            return getattr(self.to, name)

    sys.stdout, sys.stderr = Tee(out), Tee(err)
    rc = 1
    try:
        rc = fn() or 0
    except SystemExit as e:
        rc, last[0] = (1, e.code) if isinstance(e.code, str) else (e.code or 0, last[0])
        raise
    except BaseException as e:
        last[0] = f"{type(e).__name__}: {e}"
        raise
    finally:
        sys.stdout, sys.stderr = out, err
        if flash and rc:
            o.update(state="failed", reason=f"{command}: {last[0]}")
        elif flash and image:
            o["flashed"] = sha(image)
        save(o)
        log(f"{o['owner']}: {command}: {'ok' if not rc else 'FAIL'} {last[0]}{'; session failed' if o['state'] != 'ok' else ''}")
    return rc


def end():
    o = mine()
    got = app_answers() if o["state"] != "failed" else None
    if got:
        OWNER.unlink()
        os.kill(o["pid"], 15)
        log(f"{o['owner']}: end, app answers (build {got[4]}), last flashed {o['flashed'] or 'nothing'}\npedal free")
        return 0
    o.update(state="held", reason=o["reason"] or "the app did not answer a status read")
    save(o)
    os.kill(o["pid"], 15)
    log(f"{o['owner']}: end\npedal NOT OK, held: {o['reason']}")
    return 1


def recover():
    import iterate
    o = mine()
    name, want = (RIG / "good-image").read_text().split()
    image = RIG / "images" / name
    if not sha(image).startswith(want):
        sys.exit(f"{image} does not match good-image sha {want}")
    found = scan()
    if [k for k, _ in found] not in (["app"], ["loader"]):
        log(f"{o['owner']}: recover: found {[k for k, _ in found]}, nothing sent; session stays failed")
        sys.exit(f"recover: found {[k for k, _ in found]} on USB, the pedal needs hands")
    o.update(state="ok", reason="")
    save(o)
    return iterate.main([str(image)])


if __name__ == "__main__":
    a = sys.argv[1:]
    if a[:1] == ["begin"] and len(a) >= 2:
        print(f"export GP50_SESSION={begin(a[1], '--wait' in a, '--take-stale' in a)}")
    elif a in (["end"], ["recover"]):
        sys.exit(end() if a == ["end"] else recover())
    else:
        sys.exit(__doc__)
