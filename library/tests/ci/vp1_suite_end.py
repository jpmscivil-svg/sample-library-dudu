# WO-L2 (VP-1 C6 evidence): prints the test step's completion line once the whole suite has run:
#   VP1|C6-<job>|suite-end|<tests run>|<tests failed>
# counted from the per-test lines "VP1|C6-<job>|t|<test>|passed|failed" that each test binary printed (and its output
# file kept). Missing evidence is never a pass (VP-1). Each binary adds ONE run and ONE failed test - a failure counted
# but not individually recorded - when any of these holds, whatever its t lines say:
#   - its output file is missing or unreadable, or holds no t line at all;
#   - its exit code is abnormal (anything but 0 or 1: a crash, a signal, a harness failure), or it is 1 with no failed
#     t line;
#   - the binary's own final summary line "<passed> passed, <failed> failed, <skipped> skipped" is missing, or its
#     passed + failed / failed counts differ from the t lines (a lost or extra t line);
#   - the transcript writer (tee) for that file ended non-zero (the transcript may be incomplete).
# Exits 1 when any test failed or any evidence is missing (so the step fails), else 0. The workflow prints this line
# as the LAST line of the test step, after every other command of the step.
#   python vp1_suite_end.py <job> <output.txt>:<exit code>[:<tee exit code>] [...]
import re
import sys

SUMMARY = re.compile(r"^(\d+) passed, (\d+) failed, (\d+) skipped$")


def judge(prefix, path, rc, tee):
    """returns (run, failed) for one binary's transcript"""
    try:
        with open(path, "rb") as f: text = f.read().decode("utf-8", errors="replace").lstrip("﻿")
    except OSError as e:
        print(f"vp1_suite_end: evidence missing: {path} ({e.strerror or e})", file=sys.stderr, flush=True)
        return 1, 1
    r = fl = 0; summary = None
    for line in text.splitlines():
        line = line.rstrip("\r")
        m = SUMMARY.match(line)
        if m: summary = (int(m.group(1)), int(m.group(2)))      # the last one wins (the binary prints it once, at the end)
        if not line.startswith(prefix): continue
        status = line.rsplit("|", 1)[-1]
        if status in ("passed", "failed"):
            r += 1; fl += status == "failed"
    problems = []
    if r == 0: problems.append("no per-test lines")
    if rc not in (0, 1): problems.append(f"abnormal exit code {rc}")
    elif rc == 1 and fl == 0: problems.append("exit 1 without a failed test line")
    elif rc == 0 and fl > 0: problems.append("exit 0 with a failed test line")
    if summary is None: problems.append("no final summary line")
    elif summary != (r - fl, fl): problems.append(f"summary {summary[0]} passed/{summary[1]} failed differs from t lines {r - fl}/{fl}")
    if tee != 0: problems.append(f"transcript writer exit {tee}")
    if problems:
        print(f"vp1_suite_end: {path}: " + "; ".join(problems) + ": counted as one more failed test", file=sys.stderr, flush=True)
        r += 1; fl += 1
    return r, fl


def main(argv):
    job = argv[1]
    prefix = f"VP1|C6-{job}|t|"
    run = failed = 0
    for arg in argv[2:]:
        # <path>:<rc>[:<tee>]; a Windows path keeps its drive colon (only trailing integer fields are split off)
        nums = []
        while len(nums) < 2 and ":" in arg and re.fullmatch(r"-?\d*", arg.rpartition(":")[2] or "x"):
            arg, _, n = arg.rpartition(":"); nums.insert(0, n)
        path = arg
        def num(s):
            try: return int(s)
            except (TypeError, ValueError): return 1
        rc = num(nums[0]) if nums else 1
        tee = num(nums[1]) if len(nums) > 1 else 0
        r, fl = judge(prefix, path, rc, tee)
        run += r; failed += fl
    print(f"VP1|C6-{job}|suite-end|{run}|{failed}", flush=True)
    return 1 if failed else 0


if __name__ == "__main__":
    sys.exit(main(sys.argv))
