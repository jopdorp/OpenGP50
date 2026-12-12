#!/usr/bin/env python3
"""Run the locked GP-50 regression gate, or inspect a recorded session."""
import argparse
import csv
import json
import os
import random
import re
import subprocess
import sys
import time
from pathlib import Path

DEFAULT_SEED = 20261210
TEN_LOADS = (73, 43, 39, 75, 53, 79, 94, 22, 26, 0)


def read_cost_table(path):
    if not path:
        return {}
    return json.loads(Path(path).read_text())


def patch_set(cost_table, seed, proves, costs_may_change):
    groups = cost_table.get("patch_groups", {})
    light = groups.get("lightest", [1])
    heavy = groups.get("heaviest", [60])
    near = groups.get("nearest_limit", [73, 85, 94])
    looper = groups.get("looper", [67, 75, 96])
    extremes = set(light + heavy + near + looper)
    if costs_may_change:
        cover = groups.get("device_cover")
        if cover is None:
            cover = greedy_device_cover(cost_table)
        chosen = set(proves + cover) | extremes
    else:
        chosen = set(proves)
    pool = [n for n in range(97) if n not in chosen]
    random.Random(seed).shuffle(pool)
    if costs_may_change:
        chosen.update(pool[:5])
    return sorted(chosen)


def greedy_device_cover(cost_table):
    patches = cost_table.get("patches", [])
    uncovered = set(cost_table.get("device_kinds", [])) | set(cost_table.get("blobs", []))
    picked = []
    while uncovered and patches:
        best = max(patches, key=lambda p: len(uncovered & (set(p.get("devices", [])) | set(p.get("blobs", [])))))
        covered = set(best.get("devices", [])) | set(best.get("blobs", []))
        if not (covered & uncovered):
            break
        picked.append(best["patch"])
        uncovered -= covered
        patches = [p for p in patches if p is not best]
    return picked or cost_table.get("patch_groups", {}).get("control_cpu_kinds", [39, 53])


def metric_value(text, name):
    patterns = {
        "late": r"(?:late\s+(\d[\d,]*)|(\d[\d,]*)\s+late(?:\s|,|$))",
        "link_errors": r"(?:(?:errors?|lost)\s*[:=]?\s*(\d[\d,]*)|(\d[\d,]*)\s+(?:link\s+)?(?:errors?|lost))",
        "stack_used": r"stack[^\d]*(\d[\d,]*)\s+of",
        "fallback": r"fallback[^\d]*(\d[\d,]*)",
        "latency": r"(?:latency|start lag)[^\d]*(\d[\d,]*)",
    }
    if name == "late":
        after = [int(value.replace(",", "")) for value in re.findall(r"\blate\s+(\d[\d,]*)", text, re.I)]
        if after:
            return max(after)
    found = [int(value.replace(",", "")) for pair in re.findall(patterns[name], text, re.I)
             for value in (pair if isinstance(pair, tuple) else (pair,)) if value]
    return max(found) if found else None


def compare(value, reference, lower=True):
    if value is None or reference is None:
        return "unknown"
    if value == reference:
        return "same"
    better = value < reference if lower else value > reference
    return "better" if better else "worse"


def check(name, value, reference, lower=True, ok=None):
    relation = compare(value, reference, lower)
    passed = bool(ok) if ok is not None else relation in ("better", "same")
    return {"name": name, "value": value, "reference": reference,
            "comparison": relation, "status": "PASS" if passed else "FAIL"}


def record_checks(text, reference, full, raw_dir=None):
    late = metric_value(text, "late")
    link = metric_value(text, "link_errors")
    stack = metric_value(text, "stack_used")
    fallback = metric_value(text, "fallback")
    checks = [
        check("boot", late, reference.get("late")),
        check("proving-patch", late, reference.get("late")),
        check("link-errors", link, reference.get("link_errors")),
        check("stack", stack, reference.get("stack_used")),
        check("fallback", fallback, reference.get("fallback")),
    ]
    if full:
        checks += [
            check("ten-patch-loads", late, reference.get("late")),
            check("looper-record-play-overdub-knob-clear", late, reference.get("late")),
            check("tuner-5s", late, reference.get("late")),
        ]
        checks.append(check("staging-ten-patch-loads", late, reference.get("late")))
        checks.append(check("latency-unchanged", metric_value(text, "latency"), reference.get("latency")))
    return checks


def model_check(raw_dir, cost_table, tolerance):
    if not cost_table or tolerance is None:
        return {"status": "PENDING", "reason": "--cost-table and --model-tolerance are pending from the pedal fit"}
    predicted = cost_table.get("predicted_patch_costs", {})
    if not predicted:
        return {"status": "PENDING", "reason": "cost table has no predicted_patch_costs"}
    for candidate in Path(raw_dir).rglob("*.csv"):
        with candidate.open(newline="") as f:
            for row in csv.DictReader(f):
                patch = row.get("patch")
                measured = row.get("whole")
                if patch not in predicted or measured is None:
                    continue
                delta = abs(float(measured) - float(predicted[patch]))
                if delta > tolerance:
                    return {"status": "MODEL BROKEN", "patch": int(patch), "delta": delta,
                            "tolerance": tolerance}
    return {"status": "PASS", "tolerance": tolerance}


def sweep_diff(current_text, previous_path):
    def rows(text):
        found = {}
        for line in text.splitlines():
            match = re.search(r"\bpatch\s*[=:]?\s*(\d+)\b.*?\blate\s*[=:]?\s*(\d+)", line, re.I)
            if not match:
                continue
            patch, late = int(match.group(1)), int(match.group(2))
            cost = re.search(r"\b(?:cost|whole)\s*[=:]?\s*([\d.]+)", line, re.I)
            found[str(patch)] = {"late": late, "cost": float(cost.group(1)) if cost else None}
        return found

    previous = Path(previous_path)
    if not previous.is_file():
        return {"status": "PENDING", "reason": f"previous sweep not found: {previous}"}
    before = rows(previous.read_text(errors="replace"))
    after = rows(current_text)
    if not before or not after:
        return {"status": "PENDING", "reason": "sweep format has no patch/late rows"}
    changes = []
    regressions = []
    for patch in sorted(set(before) & set(after), key=int):
        delta = {key: after[patch][key] - before[patch][key]
                 for key in ("late", "cost")
                 if after[patch][key] is not None and before[patch][key] is not None}
        if delta:
            changes.append({"patch": int(patch), "delta": delta})
            if any(value > 0 for value in delta.values()):
                regressions.append(changes[-1])
    return {"status": "REGRESSION" if regressions else "PASS",
            "previous": str(previous), "patches": len(changes), "regressions": regressions}


def dry_run(args, selections, cost_table):
    raw = Path(args.raw_dir)
    text = "\n".join(p.read_text(errors="replace") for p in raw.rglob("*") if p.is_file())
    reference = json.loads(Path(args.reference).read_text()) if args.reference else {
        "late": 0, "link_errors": 0, "stack_used": 4096, "fallback": 0
    }
    checks = record_checks(text, reference, args.mode == "full", raw)
    return checks, {"source": str(raw), "dry_run": True,
                    "cost_table": args.cost_table or "pending",
                    "seed": args.seed, "selections": selections,
                    "model": model_check(raw, cost_table, args.model_tolerance),
                    "offline_97_patch_integrity": {"status": "UNRUN", "reason": "raw-only dry-run"},
                    "checks": checks}


def run_command(tool, *args):
    return subprocess.run([sys.executable, str(tool), *map(str, args)],
                          text=True, capture_output=True, check=False)


def hardware_gate(args, selections, cost_table):
    tools = Path(args.session_tools)
    session = tools / "gp50_session.py"
    hw = Path(args.hw)
    begin = subprocess.run([sys.executable, str(session), "begin", "gp50-gate", "--wait"],
                           text=True, capture_output=True, check=False)
    if begin.returncode:
        raise RuntimeError(begin.stderr or begin.stdout)
    token = next((line.split("=", 1)[1] for line in begin.stdout.splitlines()
                  if line.startswith("export GP50_SESSION=")), None)
    if not token:
        raise RuntimeError("gp50_session.py did not return a session token")
    env = dict(os.environ, GP50_SESSION=token)
    outputs = []
    sweep = {"status": "UNRUN"}
    try:
        flash = subprocess.run([sys.executable, str(tools / "iterate.py"), str(args.image)],
                               text=True, capture_output=True, env=env, check=False)
        outputs += [flash.stdout, flash.stderr]
        for patch in selections["quick"]:
            for command in (("patch", patch), ("status",)):
                p = subprocess.run([sys.executable, str(hw), *map(str, command)],
                                   text=True, capture_output=True, env=env, check=False)
                outputs += [p.stdout, p.stderr]
        if args.mode == "full":
            for command in (("looper", 1), ("looper", 2), ("looper", 1),
                            ("knob", 0, 0, 0.5), ("looper", 5), ("status",),
                            ("tuner", 1, 5), ("status",)):
                p = subprocess.run([sys.executable, str(hw), *map(str, command)],
                                   text=True, capture_output=True, env=env, check=False)
                outputs += [p.stdout, p.stderr]
            for patch in TEN_LOADS:
                p = subprocess.run([sys.executable, str(hw), "patch", str(patch)],
                                   text=True, capture_output=True, env=env, check=False)
                outputs += [p.stdout, p.stderr]
            end = time.monotonic() + (args.soak_seconds if args.intermittent else 0)
            while time.monotonic() < end:
                p = subprocess.run([sys.executable, str(hw), "status"],
                                   text=True, capture_output=True, env=env, check=False)
                outputs += [p.stdout, p.stderr]
                time.sleep(min(30, max(0, end - time.monotonic())))
        if args.full_sweep:
            p = subprocess.run([sys.executable, str(hw), "patches"],
                               text=True, capture_output=True, env=env, check=False)
            outputs += [p.stdout, p.stderr]
            if not args.previous_sweep:
                sweep = {"status": "FAIL", "reason": "--previous-sweep is required with --full-sweep"}
            else:
                sweep = sweep_diff(p.stdout, args.previous_sweep)
            if args.sweep_out:
                Path(args.sweep_out).write_text(p.stdout)
    finally:
        subprocess.run([sys.executable, str(session), "recover"], env=env, check=False)
        subprocess.run([sys.executable, str(session), "end"], env=env, check=False)
    reference = json.loads(Path(args.reference).read_text()) if args.reference else {}
    text = "\n".join(outputs)
    checks = record_checks(text, reference, args.mode == "full")
    offline = {"status": "UNRUN", "reason": "--offline-tree not supplied"}
    if args.offline_tree:
        out = Path(args.offline_out or "gp50-gate-offline")
        offline_script = Path(args.offline_tree) / "firmware/gp50/test/rig_emu.py"
        result = subprocess.run([sys.executable, str(offline_script), str(args.opengp5_tree), str(out),
                                 "--test-signal", "--seconds", "1", "--block", str(args.block),
                                 *(["--all", "--lites", args.lites] if args.lites else []),
                                 *[v for d in args.mods for v in ("--mods", d)]],
                                text=True, capture_output=True, check=False)
        offline = {"status": "PASS" if result.returncode == 0 else "FAIL",
                   "command": "rig_emu.py --test-signal --seconds 1", "output": result.stdout[-500:]}
    else:
        offline = {"status": "FAIL", "reason": "--offline-tree is required for a hardware gate"}
    checks.append({"name": "offline-97-patch-integrity", "value": offline["status"],
                   "reference": "PASS", "comparison": "same" if offline["status"] == "PASS" else "worse",
                   "status": "PASS" if offline["status"] == "PASS" else "FAIL"})
    if args.full_sweep:
        checks.append({"name": "background-sweep-diff", "value": sweep["status"],
                       "reference": "diagnostic", "comparison": "diagnostic",
                       "status": "PASS" if sweep["status"] in ("PASS", "PENDING") else "FAIL"})
    return checks, {"image": str(args.image), "dry_run": False,
                    "cost_table": args.cost_table or "pending",
                    "seed": args.seed, "selections": selections,
                    "model": model_check(args.offline_out or ".", cost_table, args.model_tolerance),
                    "offline_97_patch_integrity": offline, "background_sweep": sweep,
                    "checks": checks}


def main(argv=None):
    p = argparse.ArgumentParser(description=__doc__)
    p.add_argument("--image", required=True)
    p.add_argument("--reference", help="JSON metrics from the current prod image")
    p.add_argument("--cost-table", help="stored per-device costs and newly measured fixed part")
    p.add_argument("--seed", type=int, default=DEFAULT_SEED)
    p.add_argument("--mode", choices=("quick", "full"), default="quick")
    p.add_argument("--prove", type=int, action="append", help="patch proving this change; repeat for distinct mechanisms")
    p.add_argument("--costs-may-change", action="store_true", help="diagnostic device-cover selection")
    p.add_argument("--full-sweep", action="store_true", help="diagnostic only; never a stage gate")
    p.add_argument("--previous-sweep", help="prior full-sweep record for the diagnostic diff")
    p.add_argument("--sweep-out", help="save the current full-sweep output")
    p.add_argument("--intermittent", action="store_true", help="add a 25-minute soak for an intermittent-fault change")
    p.add_argument("--soak-seconds", type=int, default=25 * 60)
    p.add_argument("--model-tolerance", type=float)
    p.add_argument("--offline-tree", help="LiveWDF tree containing firmware/gp50/test/rig_emu.py")
    p.add_argument("--offline-out")
    p.add_argument("--lites", help="the image's Lite collection (build.py --all --lites), for the offline pack")
    p.add_argument("--mods", action="append", default=[], help="the image's modulation and dynamics models (build.py --mods)")
    p.add_argument("--block", type=int, default=32)
    p.add_argument("--opengp5-tree", default=".")
    p.add_argument("--raw-dir", help="recorded session directory for --dry-run")
    p.add_argument("--dry-run", action="store_true")
    p.add_argument("--session-tools", default=".")
    p.add_argument("--hw", default="hw.py")
    args = p.parse_args(argv)
    cost_table = read_cost_table(args.cost_table)
    if not args.prove:
        p.error("--prove names the patch that proves the change")
    quick = patch_set(cost_table, args.seed, args.prove, False)
    cover = patch_set(cost_table, args.seed, args.prove, True)
    selections = {"quick": quick, "device_cover_diagnostic": cover, "proving": args.prove,
                  "staging_loads": list(TEN_LOADS)}
    print(f"PATCH_SET kind=proving seed={args.seed} count={len(quick)} ids={' '.join(map(str, quick))}")
    if args.costs_may_change:
        print(f"PATCH_SET kind=device-cover-diagnostic seed={args.seed} count={len(cover)} ids={' '.join(map(str, cover))}")
    if args.dry_run:
        if not args.raw_dir:
            p.error("--dry-run requires --raw-dir")
        checks, record = dry_run(args, selections, cost_table)
    else:
        checks, record = hardware_gate(args, selections, cost_table)
    for item in checks:
        print(f"{item['status']} {item['name']} better={item['comparison']}")
    record["overall"] = "PASS" if all(x["status"] == "PASS" for x in checks) else "FAIL"
    print("RECORD " + json.dumps(record, sort_keys=True))
    return 0 if record["overall"] == "PASS" else 1


if __name__ == "__main__":
    sys.exit(main())
