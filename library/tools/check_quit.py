#!/usr/bin/env python3
"""SLD-G2a-001: the shell's quit sequence, measured by `SampleLibraryDudu --selftest` while a 300 000-row source removal
runs and a "Like a file..." job is active. PASS: the removal was really running (>= 3 batches before the quit), the
sequence completed (nothing left running, stores closed) and its elapsed time is within L-P12 (normal shutdown < 2 s);
the 10 s hard limit is the sequence's own bound. Prints the measurement either way."""
import json, sys

def main(path):
    text = open(path, encoding="utf-8-sig", errors="replace").read()
    line = next((l for l in text.splitlines() if l.startswith("{")), "")
    q = json.loads(line).get("quit") if line else None
    if not isinstance(q, dict):
        print("FAIL: no quit measurement in", path); return 1
    print(f"quit: {q.get('ms')} ms, complete={q.get('complete')}, phase={q.get('phase')!r}, removal batches before quit={q.get('removal_batches_before_quit')}")
    bad = []
    if not isinstance(q.get("removal_batches_before_quit"), int) or q["removal_batches_before_quit"] < 3: bad.append("the removal was not running at the quit")
    if q.get("complete") is not True: bad.append("the quit did not complete")
    if not isinstance(q.get("ms"), int) or q["ms"] >= 2000: bad.append("L-P12: quit took >= 2 s")
    for b in bad: print("FAIL:", b)
    return 1 if bad else 0

if __name__ == "__main__":
    sys.exit(main(sys.argv[1]))
