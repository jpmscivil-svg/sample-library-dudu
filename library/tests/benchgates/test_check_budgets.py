# WO-L2 (BenchGates): runs library/tools/check_budgets.py on every fixture of fixtures.py and checks the full output
# contract: 31 gate lines in order with the expected PASS/FAIL (each expected FAIL naming its field, or "input rejected"),
# "INPUT REJECTED: <reason>" first for a whole-file rejection, the exact summary line last, exit 0 only for 31 of 31
# passed, and normal termination (no traceback, nothing on stderr). Exit 0 when every fixture is as expected.
#   python test_check_budgets.py [path/to/check_budgets.py]
import os, subprocess, sys, tempfile

HERE = os.path.dirname(os.path.abspath(__file__))
sys.dont_write_bytecode = True                       # no __pycache__ in the source tree
sys.path.insert(0, HERE)
import fixtures  # noqa: E402

CHECKER = sys.argv[1] if len(sys.argv) > 1 else os.path.join(HERE, "..", "..", "tools", "check_budgets.py")
LABELS = [  # the gate labels of check_budgets.py (observer calibration C-L2-1, labels.json): the output oracle
    "corpus indexed", "sources registered", "L-P1 start, warm (ms)", "L-P2 filter p95 idle (ms)", "L-P2 filter p95 while indexing (ms)",
    "L-P4 audition prefetched p95 (ms)", "L-P4 audition not-yet-decoded p95, OS cache warm (ms)", "L-P7 index bytes per file",
    "L-P7 WAL+SHM after indexing (bytes)", "L-P7 WAL+SHM peak while indexing (bytes)", "L-P8 UI process (MB)", "audition cache budget (bytes)",
    "worker peak (MB, every worker of the run incl. large files)", "worker cap", "L-P12 cancel takes effect (a running scan stops)",
    "L-P12 shutdown (ms)", "L-P13 idle CPU (%)", "L-P3 similarity p95 (ms, real descriptors, global + family)",
    "L-P7 vector bytes per audio (stored pages per descriptor)", "similarity analysis complete", "similarity queries answered",
    "L-P3 cold similarity query incl. index rebuild (ms)", "50k items tagged for the rule queries",
    "L-P2 rule query p95 with 50k tagged, same view again (ms)",
    "L-P2 first page, cold (first after a user-data change), count in the background: p95 (ms)",
    "background counts exact and correct (cold views)", "rapid view changes: newest count delivered, never an older one after it",
    "L-P2 page p95 during rapid view changes (ms)", "L-P2 page p95 while editing + indexing with counts running (ms)",
    "count exact and correct once the data is still", "L-P8 UI process peak incl. the background count (MB)"]


def judge(fid, kind, out, err, code, fails, fields):
    problems = []
    lines = out.splitlines()
    gate_lines = [l for l in lines if l.startswith("PASS  ") or l.startswith("FAIL  ")]
    if err.strip() or "Traceback" in out: problems.append("abnormal termination / stderr: " + (err.strip() or "traceback")[:200])
    if len(gate_lines) != 31: problems.append(f"{len(gate_lines)} gate lines, expected 31")
    for i, l in enumerate(gate_lines[:31], start=1):
        status, rest = l[:4], l[6:]
        if not rest.startswith(LABELS[i - 1] + ":"): problems.append(f"gate {i} label: {rest[:60]!r}")
        want = "FAIL" if i in fails else "PASS"
        if status != want: problems.append(f"gate {i} {status}, expected {want}: {l[:160]}")
        if want == "FAIL":
            if kind == "rejected" and "input rejected" not in l: problems.append(f"gate {i} lacks 'input rejected'")
            for f in fields.get(i, []):
                if f == "missing":
                    if ": missing" not in l: problems.append(f"gate {i} lacks reason 'missing': {l[:160]}")
                elif f"field {f}" not in l: problems.append(f"gate {i} does not name field {f}: {l[:160]}")
    summary = f"31 of 31 evaluated, {len(fails)} failed"
    if not lines or lines[-1] != summary: problems.append(f"last line {lines[-1] if lines else ''!r}, expected {summary!r}")
    if kind == "rejected":
        if not lines or not lines[0].startswith("INPUT REJECTED: "): problems.append("first line is not 'INPUT REJECTED: <reason>'")
    elif any(l.startswith("INPUT REJECTED") for l in lines): problems.append("unexpected INPUT REJECTED")
    for l in lines[:-1]:                              # every line is one contract line; input text never adds one
        if not (l.startswith(("PASS  ", "FAIL  ", "INFO  ")) or (l.startswith("INPUT REJECTED: ") and l is lines[0])):
            problems.append(f"line outside the contract: {l[:80]!r}")
    if any(ch in out for ch in "\r\x0b\x0c\x1c\x1d\x1e\x85\u2028\u2029"): problems.append("a line-break character inside the output")
    want_code = 0 if not fails else 1
    if code != want_code: problems.append(f"exit {code}, expected {want_code}")
    return problems


def main():
    bad = n = 0
    with tempfile.TemporaryDirectory() as tmp:
        good_rows = None
        for fid, text, fails, fields, kind in fixtures.fixtures():
            p = os.path.join(tmp, "f.json")
            with open(p, "wb") as f: f.write(text if isinstance(text, bytes) else text.encode("utf-8"))
            r = subprocess.run([sys.executable, CHECKER, p], capture_output=True, text=True, encoding="utf-8", errors="replace")
            n += 1
            problems = judge(fid, kind, r.stdout, r.stderr, r.returncode, fails, fields)
            rows = [l for l in r.stdout.splitlines() if l.startswith(("PASS  ", "FAIL  "))] + [r.stdout.splitlines()[-1] if r.stdout else ""]
            if kind == "good": good_rows = rows
            if kind == "info" and rows != good_rows: problems.append("gate rows or summary differ from the good JSON")
            if "longint" in fid:                          # also under a lower interpreter int/str digit limit (1ce3)
                r2 = subprocess.run([sys.executable, CHECKER, p], capture_output=True, text=True, encoding="utf-8", errors="replace",
                                    env=dict(os.environ, PYTHONINTMAXSTRDIGITS="640"))
                problems += ["PYTHONINTMAXSTRDIGITS=640: " + x for x in judge(fid, kind, r2.stdout, r2.stderr, r2.returncode, fails, fields)]
            if problems:
                bad += 1
                print(f"UNEXPECTED {fid}: " + " | ".join(problems[:4]))
        # no input file at all: still the contract
        r = subprocess.run([sys.executable, CHECKER], capture_output=True, text=True)
        n += 1
        pr = judge("no-argument", "rejected", r.stdout, r.stderr, r.returncode, list(range(1, 32)), {})
        if pr: bad += 1; print("UNEXPECTED no-argument: " + " | ".join(pr[:4]))
    print(f"check_budgets.py contract: {n - bad} of {n} fixtures as expected")
    return 1 if bad else 0


if __name__ == "__main__":
    sys.exit(main())
