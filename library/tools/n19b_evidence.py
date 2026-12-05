#!/usr/bin/env python3
"""SLD-G2a-002: the N19 B checker's inputs as one compressed, independently checkable bundle (no owner files: the run is
synthetic). The Process Monitor capture is reduced to every record whose path is under <base> (any process: sources,
data root, sentinels) plus every app-process record with an unresolved device path - all that n19b_check.py decides on -
so re-running the checker on the bundle gives the same verdict. The full capture's row count and SHA-256 are recorded.

    n19b_evidence.py <base> <procmon.csv> <out.zip> <file>...      (the JSON inputs, the report, the session log)
    n19b_evidence.py --print <out.zip>                              base64 between markers (CI log transport)
"""
import base64, csv, hashlib, io, os, sys, zipfile

APP = {"sld_fullrun.exe", "samplelibrarydudu.exe"}


def norm(p):
    p = (p or "").replace("/", "\\")
    for pre in ("\\\\?\\", "\\??\\"):
        if p.startswith(pre):
            p = p[len(pre):]
    return p.rstrip("\\").lower()


def main():
    if len(sys.argv) == 3 and sys.argv[1] == "--print":
        data = open(sys.argv[2], "rb").read()
        print(f"----- BEGIN N19B EVIDENCE {os.path.basename(sys.argv[2])} sha256={hashlib.sha256(data).hexdigest()} bytes={len(data)} -----")
        b = base64.b64encode(data).decode()
        for i in range(0, len(b), 120):
            print(b[i:i + 120])
        print("----- END N19B EVIDENCE -----")
        return 0
    base, fcsv, out = sys.argv[1:4]
    root = norm(base)
    h = hashlib.sha256(open(fcsv, "rb").read()).hexdigest()
    kept, total = io.StringIO(), 0
    with open(fcsv, encoding="utf-8-sig", errors="replace", newline="") as f:
        r = csv.reader(f); w = csv.writer(kept, quoting=csv.QUOTE_ALL, lineterminator="\r\n")
        cols = next(r); w.writerow(cols)
        pn, pa = cols.index("Process Name"), cols.index("Path")
        for row in r:
            total += 1
            if len(row) != len(cols):
                w.writerow(row); continue                       # malformed rows are kept: the checker must see them
            p = norm(row[pa])
            if p == root or p.startswith(root + "\\") or (row[pn].lower() in APP and p.startswith("\\device\\")):
                w.writerow(row)
    with zipfile.ZipFile(out, "w", zipfile.ZIP_DEFLATED, compresslevel=9) as z:
        z.writestr("procmon-filtered.csv", kept.getvalue().encode("utf-8-sig"))
        z.writestr("procmon-full.txt", f"full capture: {total} records, sha256 {h} (the complete CSV is in the CI artifact)\n")
        for x in sys.argv[4:]:
            if os.path.isfile(x):
                z.write(x, os.path.basename(x))
    print(f"evidence bundle {out}: {os.path.getsize(out)} bytes; procmon {total} records -> filtered")
    return 0


if __name__ == "__main__":
    sys.exit(main())
