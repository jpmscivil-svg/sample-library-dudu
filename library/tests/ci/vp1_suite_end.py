# WO-L2 (VP-1 C6 evidence): prints the test step's completion line once the whole suite has run:
#   VP1|C6-<job>|suite-end|<tests run>|<tests failed>
# counted from the per-test lines "VP1|C6-<job>|t|<test>|passed|failed" that each test binary printed (and its output
# file kept). A binary that ended non-zero without a failed t line (a crash, a harness failure) adds one run and one
# failed test: a failure counted but not individually recorded. Missing evidence is never a pass (VP-1): an output file
# that is missing or unreadable, or holds no t line at all, also adds one run and one failed test, whatever the exit code.
# Exits 1 when any test failed or any evidence is missing (so the step fails), else 0. The workflow prints this line
# as the LAST line of the test step (an EXIT trap / finally), after every other command of the step.
#   python vp1_suite_end.py <job> <output.txt>:<exit code> [<output.txt>:<exit code> ...]
import sys


def main(argv):
    job = argv[1]
    prefix = f"VP1|C6-{job}|t|"
    run = failed = 0
    for arg in argv[2:]:
        path, _, code = arg.rpartition(":")
        try: rc = int(code)
        except ValueError: rc = 1
        try:
            with open(path, "rb") as f: text = f.read().decode("utf-8", errors="replace").lstrip("﻿")
        except OSError as e:
            text = None
            print(f"vp1_suite_end: evidence missing: {path} ({e.strerror or e})", file=sys.stderr, flush=True)
        r = fl = 0
        for line in (text or "").splitlines():
            line = line.rstrip("\r")
            if not line.startswith(prefix): continue
            status = line.rsplit("|", 1)[-1]
            if status in ("passed", "failed"):
                r += 1; fl += status == "failed"
        if text is not None and r == 0:
            print(f"vp1_suite_end: no per-test lines in {path} (exit {rc}): evidence missing", file=sys.stderr, flush=True)
        if (rc != 0 and fl == 0) or r == 0: r += 1; fl += 1
        run += r; failed += fl
    print(f"VP1|C6-{job}|suite-end|{run}|{failed}", flush=True)
    return 1 if failed else 0


if __name__ == "__main__":
    sys.exit(main(sys.argv))
