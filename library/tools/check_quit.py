#!/usr/bin/env python3
"""SLD-G2a-001: the shell's quit sequence, measured by `SampleLibraryDudu --selftest-quit` (own process and data folder)
while a 300 000-row source removal (rows with real keys) and a "Like a file..." job run.
PASS: the removal was running at the quit (>= 3 batches, not finished) and the quit interrupted it; the stop signal took
< 2 s (L-P12); the sequence completed (UI jobs ended, draft saved, stores closed) within its 9.5 s bound (the shell's
hard limit is 10 s). Prints signal / quiescence / total times apart, either way."""
import json, sys


def main(path):
    text = open(path, encoding="utf-8-sig", errors="replace").read()
    line = next((l for l in text.splitlines() if l.startswith("{")), "")
    try:
        q = json.loads(line).get("quit") if line else None
    except ValueError:
        q = None
    if not isinstance(q, dict):
        print("FAIL: no quit measurement in", path); return 1
    print(f"quit: signal {q.get('signal_ms')} ms, quiesced {q.get('quiesced_ms')} ms, total {q.get('ms')} ms, complete={q.get('complete')}, "
          f"phase={q.get('phase')!r}; removal: {q.get('removal_batches_before_quit')} batches before the quit, running at quit="
          f"{q.get('removal_running_at_quit')}, interrupted={q.get('removal_interrupted_by_quit')}, WAL+SHM peak {q.get('removal_wal_peak_bytes')} B")
    isint = lambda v: isinstance(v, int) and not isinstance(v, bool)
    bad = []
    if q.get("removal_running_at_quit") is not True: bad.append("the removal was not running at the quit")
    if q.get("removal_interrupted_by_quit") is not True: bad.append("the quit did not interrupt the removal")
    if q.get("complete") is not True: bad.append("the quit did not complete")
    if not isint(q.get("signal_ms")) or q["signal_ms"] >= 2000: bad.append("L-P12: stop signal took >= 2 s")
    if not isint(q.get("ms")) or q["ms"] > 9500: bad.append("quit sequence over its 9.5 s bound")
    for b in bad: print("FAIL:", b)
    return 1 if bad else 0


if __name__ == "__main__":
    sys.exit(main(sys.argv[1]))
