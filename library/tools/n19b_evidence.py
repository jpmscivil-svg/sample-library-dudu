#!/usr/bin/env python3
"""SLD-G2a-002: the N19 B checker's inputs as one compressed, independently checkable bundle (no owner files: the run is
synthetic). The Process Monitor capture is reduced to every record whose path is under <base> (any process: sources,
data root, sentinels) plus every app-process record with an unresolved device path - all that n19b_check.py decides on -
so re-running the checker on the bundle gives the same verdict. The full capture's row count and SHA-256 are recorded.

    n19b_evidence.py <base> <procmon.csv> <out.zip> <file>...      (the JSON inputs, the report, the session log)
    n19b_evidence.py --print <out.zip>                              base64 between markers (CI log transport)
"""
import base64, csv, hashlib, io, json, os, sys, tempfile, zipfile

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import n19b_check as chk                                  # the checker's own normalisation and attribution

APP = {"sld_fullrun.exe", "samplelibrarydudu.exe"}
csv.field_size_limit(min(sys.maxsize, 2 ** 31 - 1))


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
    root = chk.norm(base); src = chk.norm(os.path.join(base, "Samples"))
    h = hashlib.sha256(open(fcsv, "rb").read()).hexdigest()
    kept, total = io.StringIO(), 0
    with open(fcsv, encoding="utf-8-sig", errors="replace", newline="") as f:
        r = csv.reader(f); w = csv.writer(kept, quoting=csv.QUOTE_ALL, lineterminator="\r\n")
        cols = next(r); w.writerow(cols)
        pn, pa, pd = cols.index("Process Name"), cols.index("Path"), cols.index("Detail")
        for row in r:
            total += 1
            if len(row) != len(cols):
                w.writerow(row); continue                       # malformed rows are kept: the checker must see them
            p = chk.norm(row[pa])
            app = row[pn].lower() in APP
            # every record the checker decides on (G2C-14): under <base>; an app record that may alias a source; an app
            # record naming a target in Detail
            if chk.under(p, root) or (app and (chk.source_alias(p, src) or chk.FILENAME_IN_DETAIL.search(row[pd] or ""))):
                w.writerow(row)
    with open(os.path.join(os.path.dirname(os.path.abspath(out)), "procmon-filtered.csv"), "wb") as f:
        f.write(kept.getvalue().encode("utf-8-sig"))         # beside the bundle: the controls run on it (same verdict)
    with zipfile.ZipFile(out, "w", zipfile.ZIP_DEFLATED, compresslevel=9) as z:
        z.writestr("procmon-filtered.csv", kept.getvalue().encode("utf-8-sig"))
        z.writestr("procmon-full.txt", f"full capture: {total} records, sha256 {h} (the complete CSV is in the CI artifact)\n")
        for x in sys.argv[4:]:
            if os.path.isfile(x):
                z.write(x, os.path.basename(x))
    print(f"evidence bundle {out}: {os.path.getsize(out)} bytes; procmon {total} records -> filtered")
    # the bundle must give the same verdict as the full capture (checked here, on the bundle's own files)
    names = {os.path.basename(x): x for x in sys.argv[4:]}
    need = ("digest-before.json", "digest-after.json", "usn-start.json", "usn.json", "manifest.json", "n19b-report.json")
    if all(n in names for n in need):
        with tempfile.TemporaryDirectory() as td:
            fc = os.path.join(td, "procmon-filtered.csv")
            with open(fc, "wb") as f:
                f.write(kept.getvalue().encode("utf-8-sig"))
            try:
                rep = chk.decide(base, fc, names["digest-before.json"], names["digest-after.json"], names["usn-start.json"], names["usn.json"], names["manifest.json"])
                bundle = rep["verdict"]
            except Exception as e:
                bundle = f"error {type(e).__name__}"
        with open(names["n19b-report.json"], encoding="utf-8") as f:
            full = json.load(f).get("verdict")
        print(f"verdict on the full capture: {full}; on the bundle: {bundle}")
        if bundle != full:
            print("ERROR: the bundle does not reproduce the verdict"); return 1
    return 0


if __name__ == "__main__":
    sys.exit(main())
