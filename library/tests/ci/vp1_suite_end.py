# WO-L2 (VP-1 C6 evidence): prints the test step's completion line once the whole suite has run:
#   VP1|C6-<job>|suite-end|<tests run>|<tests failed>
# counted from the per-test lines "VP1|C6-<job>|t|<test>|passed|failed" that each test binary printed (and its output
# file kept). A binary that ended non-zero without a failed t line (a crash, a harness failure) adds one run and one
# failed test: a failure counted but not individually recorded. Always exits 0; the workflow step decides its result.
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
        except OSError:
            text = ""
        r = fl = 0
        for line in text.splitlines():
            line = line.rstrip("\r")
            if not line.startswith(prefix): continue
            status = line.rsplit("|", 1)[-1]
            if status in ("passed", "failed"):
                r += 1; fl += status == "failed"
        if rc != 0 and fl == 0: r += 1; fl += 1
        run += r; failed += fl
    print(f"VP1|C6-{job}|suite-end|{run}|{failed}", flush=True)
    return 0


if __name__ == "__main__":
    sys.exit(main(sys.argv))
