#!/usr/bin/env python3
"""WO-L1 §4 rules 1-4 as executable checks over harness outputs (the author's own checks; not the sealed acceptance tests).

  python3 library/eval/check_rules.py --v1 v1.json [--v1-repeat v1b.json] [--variant D1.json ...] [--isolation-base SHA]

Prints one line per rule (PASS / FAIL / NOT RUN) and exits 1 if any rule that was run fails. A rule whose inputs were not
given is reported as NOT RUN, never as a pass.
"""
import argparse
import json
import subprocess
import sys

# WO-L1 §4 rule 1: Fable's F10 figures for shipped v1, no preparation; tolerance +/-0.01
REPRO_INVARIANCE = {
    "resampled x2 (e.g. 44.1k->88.2k)": 0.54,
    "200 ms leading silence": 0.81,
    "1 s trailing silence": 0.87,
    "resampled 44100->48000": 0.90,
    "gain -12 dB": 0.96,
}
REPRO_SIBLINGS = {"p_at_1": 0.585, "p_at_1_same_folder": 0.613}
TOL = 0.01
ISOLATION_ALLOWED = ("library/eval/", ".github/workflows/eval.yml")
VARIANTS = ("D1", "D2", "D3")                      # WO-L1 rule 2: each of D1, D2, D3, evaluated once
SAME_RUN_PROVENANCE = ("corpus_commit", "filelist_sha256", "library_commit", "compiler")


def load(p):
    with open(p, encoding="utf-8") as f:
        return json.load(f)


def rule_reproduction(v1):
    misses = []
    for name, want in REPRO_INVARIANCE.items():
        got = v1.get("invariance", {}).get(name, {}).get("top1")
        if got is None or abs(got - want) > TOL + 1e-9:
            misses.append(f"I top-1 {name}: {got} vs {want}")
    for k, want in REPRO_SIBLINGS.items():
        got = v1.get("siblings", {}).get(k)
        if got is None or abs(got - want) > TOL + 1e-9:
            misses.append(f"R {k}: {got} vs {want}")
    return not misses, misses


def rule_discrimination(v1, variants):
    base = v1["siblings"]["p_at_1"]
    bad = []
    methods = [v.get("method") for v in variants]
    if sorted(methods) != sorted(VARIANTS):
        bad.append(f"variants must be exactly {', '.join(VARIANTS)} once each, got {methods}")
    p1 = v1.get("provenance") or {}
    for v in variants:
        pv = v.get("provenance") or {}
        for k in SAME_RUN_PROVENANCE:
            if pv.get(k) is None or pv.get(k) != p1.get(k):
                bad.append(f"{v.get('method')}: provenance {k} {pv.get(k)!r} differs from v1 {p1.get(k)!r}")
    if bad:
        return False, bad
    for v in variants:
        s = v["siblings"]
        lo, hi = s["ci95"]
        if not (s["p_at_1"] < base and hi < base):
            bad.append(f"{v['method']}: P@1 {s['p_at_1']} ci95 [{lo}, {hi}] vs v1 {base}")
    return not bad, bad


def strip_wall(doc):
    doc = json.loads(json.dumps(doc))
    doc.get("provenance", {}).pop("wall_s", None)
    return doc


def rule_determinism(p1, p2):
    with open(p1, "rb") as f1, open(p2, "rb") as f2:
        a, b = f1.read(), f2.read()
    # byte comparison of the files with only the wall-time line removed (the writer puts each key on its own line)
    la = [l for l in a.splitlines() if not l.strip().startswith(b'"wall_s"')]
    lb = [l for l in b.splitlines() if not l.strip().startswith(b'"wall_s"')]
    return la == lb and strip_wall(load(p1)) == strip_wall(load(p2)), []


def rule_isolation(base, cwd=None):
    # --no-renames: a file moved into an allowed path is listed as a deletion (old path) plus an addition (new path),
    # so the old path outside the allowed set is caught. -z: paths with spaces or unusual characters stay whole.
    r = subprocess.run(["git", "diff", "--no-renames", "--no-ext-diff", "--name-only", "-z", base, "HEAD"],
                       capture_output=True, text=True, cwd=cwd)
    if r.returncode != 0:
        return False, [r.stderr.strip()]
    bad = [p for p in r.stdout.split("\0") if p and not (p.startswith(ISOLATION_ALLOWED[0]) or p == ISOLATION_ALLOWED[1])]
    return not bad, bad


def main(argv=None):
    ap = argparse.ArgumentParser()
    ap.add_argument("--v1", required=True)
    ap.add_argument("--v1-repeat")
    ap.add_argument("--variant", action="append", default=[])
    ap.add_argument("--isolation-base")
    a = ap.parse_args(argv)
    v1 = load(a.v1)
    if v1.get("method") != "v1":
        print(f"--v1 file is method {v1.get('method')!r}, not v1")
        return 1
    results = [("1 reproduction", *rule_reproduction(v1))]
    results.append(("2 discrimination", *rule_discrimination(v1, [load(p) for p in a.variant])) if a.variant else ("2 discrimination", None, ["no variants given"]))
    results.append(("3 determinism", *rule_determinism(a.v1, a.v1_repeat)) if a.v1_repeat else ("3 determinism", None, ["no repeat run given"]))
    results.append(("4 isolation (diff part)", *rule_isolation(a.isolation_base)) if a.isolation_base else ("4 isolation (diff part)", None, ["no base given"]))
    failed = False
    for name, ok, notes in results:
        state = "NOT RUN" if ok is None else ("PASS" if ok else "FAIL")
        failed |= ok is False
        print(f"rule {name}: {state}" + ("" if not notes else " - " + "; ".join(notes)))
    print("rule 4 also needs the library workflow (existing library tests) green on the same commit")
    return 1 if failed else 0


if __name__ == "__main__":
    sys.exit(main())
