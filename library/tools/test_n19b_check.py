#!/usr/bin/env python3
"""SLD-G2a-002: positive and negative controls for tools/n19b_check.py (fail-closed).

    test_n19b_check.py                       synthetic evidence: the complete run PASSES; every control below gets the
                                             verdict it must get (INVALID for incomplete / foreign evidence, FAIL for a
                                             violation)
    test_n19b_check.py --real <base> <procmon.csv> <digest-before> <digest-after> <usn-start> <usn-end> <manifest>
                                             the REAL Windows evidence must PASS (positive control: a known read-only
                                             run), and the same controls applied to COPIES of it must be caught
Exit 0 when every control is caught; prints one line per control.
"""
import copy, csv, io, json, os, subprocess, sys, tempfile

HERE = os.path.dirname(os.path.abspath(__file__))
CHECKER = os.path.join(HERE, "n19b_check.py")
RID = "0123456789abcdef0123456789abcdef"
COLS = ["Time of Day", "Process Name", "PID", "Operation", "Path", "Result", "Detail"]
RD = "Desired Access: Generic Read, Disposition: Open, Options: Synchronous IO Non-Alert, Non-Directory File, Attributes: n/a, ShareMode: Read, Write, Delete"


def digest_obj(kind, sha=None):
    o = {"kind": kind, "size": 100 if kind == "file" else 0, "created": 1, "written": 2, "changed": 3, "attributes": 32,
         "file_id": None, "links": 1, "reparse_tag": 0, "object_id": "none", "ea_size": 0, "streams": "::$DATA:100;" if kind == "file" else "",
         "security": "ab" * 32, "short_name": "-", "read_ok": True}
    if kind == "file":
        o["sha256"] = sha or "cd" * 32
    return o


def synthetic(base):
    objs = [".", "a.wav", "d", "d\\b.wav"]
    man = {"run_id": RID, "source_root": base + "\\Samples", "object_count": len(objs), "objects": objs}
    dig = {"root": base + "\\Samples", "run_id": RID, "platform": "windows", "objects": {}, "last_access": {}}
    for i, r in enumerate(objs):
        o = digest_obj("dir" if r in (".", "d") else "file", ("%02x" % i) * 32)
        o["file_id"] = "00aa:%032x" % (i + 1)
        dig["objects"][r] = o; dig["last_access"][r] = "5"
    us = {"run_id": RID, "journal_id": "77", "start_usn": "1000", "lowest_valid_usn": "10", "objects": 4,
          "frns": {"%032x" % (i + 1): r for i, r in enumerate(objs)}}
    ue = {"run_id": RID, "journal_id": "77", "journal_id_now": "77", "start_usn": "1000", "end_usn": "5000", "records_read": 40,
          "records_touching_sources": [{"usn": "1200", "frn": "%032x" % 2, "parent": "%032x" % 1, "name": "a.wav", "reason": 0x80000000, "close_only": True}],
          "offending": 0, "close_only": 1, "verdict": "PASS"}
    S, A = base + "\\Samples", base + "\\AppData"
    rows = [
        ["1", "sld_fullrun.exe", "10", "CreateFile", base + "\\zz-n19b-start-" + RID + ".txt", "SUCCESS", "Desired Access: Generic Write, Disposition: OverwriteIf"],
        ["1b", "sld_fullrun.exe", "10", "WriteFile", base + "\\zz-n19b-start-" + RID + ".txt", "SUCCESS", "Offset: 0, Length: 5"],
        ["2", "sld_fullrun.exe", "10", "CreateFile", S, "SUCCESS", "Desired Access: Read Data/List Directory, Synchronize, Disposition: Open, Options: Directory, Synchronous IO Non-Alert, Attributes: n/a, ShareMode: Read, Write"],
        ["3", "sld_fullrun.exe", "10", "QueryDirectory", S, "SUCCESS", "Filter: *"],
        ["4", "SampleLibraryDudu.exe", "20", "CreateFile", S + "\\a.wav", "SUCCESS", RD],
        ["5", "SampleLibraryDudu.exe", "20", "ReadFile", S + "\\a.wav", "SUCCESS", "Offset: 0, Length: 100"],
        ["6", "SampleLibraryDudu.exe", "20", "DeviceIoControl", S + "\\a.wav", "SUCCESS", "Control: IOCTL_MOUNTDEV_QUERY_DEVICE_NAME"],
        ["7", "SampleLibraryDudu.exe", "20", "FileSystemControl", S + "\\a.wav", "SUCCESS", "Control: FSCTL_GET_REPARSE_POINT"],
        ["8", "SampleLibraryDudu.exe", "20", "CloseFile", S + "\\a.wav", "SUCCESS", ""],
        ["8b", "SampleLibraryDudu.exe", "21", "CreateFile", S + "\\d\\b.wav", "SUCCESS", RD],
        ["8c", "SampleLibraryDudu.exe", "21", "ReadFile", S + "\\d\\b.wav", "SUCCESS", "Offset: 0, Length: 100"],
        ["9", "MsMpEng.exe", "4", "ReadFile", S + "\\d\\b.wav", "SUCCESS", "Offset: 0"],
        ["10", "sld_fullrun.exe", "10", "WriteFile", base + "\\AppData\\index.sqlite-wal", "SUCCESS", "Offset: 0"],
        ["11", "sld_fullrun.exe", "10", "CreateFile", base + "\\zz-n19b-end-" + RID + ".txt", "SUCCESS", "Desired Access: Generic Write, Disposition: OverwriteIf"],
        ["12", "sld_fullrun.exe", "10", "WriteFile", base + "\\zz-n19b-end-" + RID + ".txt", "SUCCESS", "Offset: 0, Length: 3"],
        ["13", "sld_fullrun.exe", "10", "CloseFile", base + "\\zz-n19b-end-" + RID + ".txt", "SUCCESS", ""],
    ]
    return {"man": man, "before": dig, "after": copy.deepcopy(dig), "us": us, "ue": ue, "rows": rows, "cols": COLS, "base": base}


def read_real(base, fcsv, fb, fa, fus, fue, fman):
    def lj(p):
        with open(p, encoding="utf-8") as f:
            return json.load(f)
    with open(fcsv, encoding="utf-8-sig", errors="replace", newline="") as f:
        r = list(csv.reader(f))
    return {"man": lj(fman), "before": lj(fb), "after": lj(fa), "us": lj(fus), "ue": lj(fue), "rows": r[1:], "cols": r[0], "base": base}


def run(ev, tmp, csv_text=None, base=None, drop=None, raw_after=None):
    os.makedirs(tmp, exist_ok=True)
    paths = {}
    for k in ("man", "before", "after", "us", "ue"):
        paths[k] = os.path.join(tmp, k + ".json")
        if drop == k:
            continue
        with open(paths[k], "w", encoding="utf-8") as f:
            if k == "after" and raw_after is not None:
                f.write(raw_after)
            else:
                json.dump(ev[k], f)
    paths["csv"] = os.path.join(tmp, "procmon.csv")
    if drop != "csv":
        if csv_text is None:
            b = io.StringIO(); w = csv.writer(b, quoting=csv.QUOTE_ALL, lineterminator="\r\n")
            w.writerow(ev["cols"]); w.writerows(ev["rows"]); csv_text = b.getvalue()
        with open(paths["csv"], "w", encoding="utf-8-sig", newline="") as f:
            f.write(csv_text)
    out = os.path.join(tmp, "out")
    p = subprocess.run([sys.executable, "-I", CHECKER, base or ev["base"], paths["csv"], paths["before"], paths["after"],
                        paths["us"], paths["ue"], paths["man"], out], capture_output=True, text=True)
    verdict = {0: "PASS", 1: "FAIL", 2: "INVALID"}.get(p.returncode, f"rc{p.returncode}")
    if p.returncode == 1 and "Traceback" in p.stderr:
        verdict = "CRASH"                                # G2C-10: a crash is never counted as a caught FAIL
    reasons = [l for l in p.stdout.splitlines() if l.startswith(("INVALID:", "FAIL:"))]
    return verdict, reasons


def ci(ev, name):
    return ev["cols"].index(name)


def app_source_rows(ev):
    src = (ev["base"] + "\\Samples").lower()
    pn, pa = ci(ev, "Process Name"), ci(ev, "Path")
    return [i for i, r in enumerate(ev["rows"]) if len(r) > max(pn, pa) and r[pn].lower() in ("sld_fullrun.exe", "samplelibrarydudu.exe")
            and r[pa].lower().replace("/", "\\").startswith(src)]


def sentinel_row(ev, which):
    pa = ci(ev, "Path")
    tag = f"zz-n19b-{which}-"
    hits = [i for i, r in enumerate(ev["rows"]) if len(r) > pa and tag in r[pa].lower()]
    return hits[0]                                   # G2C-03: the first row naming it (a real write logs several)


def inject(ev, op, detail, proc="SampleLibraryDudu.exe", after_start=True):
    e = copy.deepcopy(ev)
    i = app_source_rows(e)[0]
    r = list(e["rows"][i]); r[ci(e, "Operation")] = op; r[ci(e, "Detail")] = detail; r[ci(e, "Process Name")] = proc
    e["rows"].insert(i + 1 if after_start else len(e["rows"]), r)
    return e


def mut(ev, f):
    e = copy.deepcopy(ev); f(e); return e


def first_file(ev):
    return next(k for k, o in ev["before"]["objects"].items() if isinstance(o, dict) and o.get("kind") == "file")


def controls(ev):
    """(name, evidence or (evidence, kwargs), expected verdict)"""
    c = []
    add = lambda n, e, v, **kw: c.append((n, e, v, kw))
    ff = first_file(ev)
    add("positive: complete read-only run", ev, "PASS")
    # journal
    add("journal verdict absent", mut(ev, lambda e: e["ue"].pop("verdict")), "INVALID")
    add("journal verdict unknown", mut(ev, lambda e: e["ue"].__setitem__("verdict", "MAYBE")), "INVALID")
    add("journal end empty ({})", mut(ev, lambda e: (e["ue"].clear())), "INVALID")
    add("journal own verdict INVALID", mut(ev, lambda e: e["ue"].update(verdict="INVALID", reason="journal id changed during the run")), "INVALID")
    add("journal end not after start", mut(ev, lambda e: e["ue"].__setitem__("end_usn", e["ue"]["start_usn"])), "INVALID")
    add("journal read no records", mut(ev, lambda e: e["ue"].__setitem__("records_read", 0)), "INVALID")
    add("journal id differs start/end", mut(ev, lambda e: e["ue"].__setitem__("journal_id", "1" + e["ue"]["journal_id"])), "INVALID")
    add("journal start without references", mut(ev, lambda e: e["us"].__setitem__("frns", {})), "INVALID")
    add("journal counts incoherent", mut(ev, lambda e: e["ue"].__setitem__("close_only", e["ue"]["close_only"] + 1)), "INVALID")
    def offend(e):
        start = int(e["ue"]["start_usn"])
        e["ue"]["records_touching_sources"].append({"usn": str(start + 1), "frn": next(iter(e["us"]["frns"])), "parent": "0", "name": "x.wav", "reason": 0x1, "close_only": False})
        e["ue"]["offending"] += 1; e["ue"]["verdict"] = "FAIL"
    add("journal offending change (DATA_OVERWRITE)", mut(ev, offend), "FAIL")
    # inventory / digests
    add("manifest inventory empty", mut(ev, lambda e: e["man"].update(objects=[], object_count=0)), "INVALID")
    add("digest before empty", mut(ev, lambda e: e["before"].update(objects={}, last_access={})), "INVALID")
    def partial(e):
        ks = sorted(e["before"]["objects"])[1::2]
        for k in ks:
            e["before"]["objects"].pop(k); e["before"]["last_access"].pop(k, None)
    add("digest before partial", mut(ev, partial), "INVALID")
    add("digest read failed on an object", mut(ev, lambda e: e["before"]["objects"][ff].update(read_ok=False, error="read_failed:content;")), "INVALID")
    add("digest field missing (sha256)", mut(ev, lambda e: e["after"]["objects"][ff].pop("sha256")), "INVALID")
    add("digest mismatch (content)", mut(ev, lambda e: e["after"]["objects"][ff].__setitem__("sha256", "ee" * 32)), "FAIL")
    add("object removed after the run", mut(ev, lambda e: (e["after"]["objects"].pop(ff), e["after"]["last_access"].pop(ff))), "FAIL")
    # identity
    add("wrong run (manifest run id)", mut(ev, lambda e: e["man"].__setitem__("run_id", "f" * 32)), "INVALID")
    add("wrong run (digest after)", mut(ev, lambda e: e["after"].__setitem__("run_id", "e" * 32)), "INVALID")
    add("wrong root (checker base)", (ev, {"base": ev["base"] + "-other"}), "INVALID")
    # procmon
    s, t = sentinel_row(ev, "start"), sentinel_row(ev, "end")
    add("procmon truncated (no end sentinel)", mut(ev, lambda e: e.__setitem__("rows", e["rows"][:t])), "INVALID")
    add("procmon sentinel-only", mut(ev, lambda e: e.__setitem__("rows", [e["rows"][s], e["rows"][t]])), "INVALID")
    add("procmon empty", mut(ev, lambda e: e.__setitem__("rows", [])), "INVALID")
    add("procmon column missing (Detail)", mut(ev, lambda e: (e.__setitem__("rows", [r[:ci(e, "Detail")] + r[ci(e, "Detail") + 1:] for r in e["rows"]]),
                                                               e.__setitem__("cols", [x for x in e["cols"] if x != "Detail"]))), "INVALID")
    add("procmon malformed row (extra field)", mut(ev, lambda e: e["rows"].insert(s + 1, e["rows"][s] + ["extra"])), "INVALID")
    pn = ci(ev, "Process Name")
    add("procmon no worker records", mut(ev, lambda e: e.__setitem__("rows", [r for r in e["rows"] if r[pn].lower() != "samplelibrarydudu.exe"])), "INVALID")
    add("procmon no worker reads", mut(ev, lambda e: e.__setitem__("rows", [r for r in e["rows"] if not (r[pn].lower() == "samplelibrarydudu.exe" and r[ci(e, "Operation")] == "ReadFile")])), "INVALID")
    add("procmon app operation after the end sentinel", inject(ev, "ReadFile", "Offset: 0", after_start=False), "INVALID")
    add("procmon: an app record on an unrelated device path is not a source", mut(ev, lambda e: e["rows"].insert(s + 1, [r if j != ci(e, "Path") else "\\Device\\HarddiskVolume3\\Windows\\x.dll" for j, r in enumerate(e["rows"][s])])), "PASS")
    add("absent procmon capture", (ev, {"drop": "csv"}), "INVALID")
    add("absent journal end", (ev, {"drop": "ue"}), "INVALID")
    add("injected WriteFile", inject(ev, "WriteFile", "Offset: 0, Length: 4"), "FAIL")
    add("injected SetBasicInformationFile", inject(ev, "SetBasicInformationFile", "CreationTime: 0"), "FAIL")
    add("injected LockFile", inject(ev, "LockFile", "Exclusive: True"), "FAIL")
    add("injected CreateFile for write", inject(ev, "CreateFile", "Desired Access: Generic Write, Disposition: Open, Options: Non-Directory File"), "FAIL")
    add("injected CreateFile OverwriteIf", inject(ev, "CreateFile", "Desired Access: Generic Read, Disposition: OverwriteIf, Options: Non-Directory File"), "FAIL")
    add("injected delete on close", inject(ev, "CreateFile", "Desired Access: Generic Read, Disposition: Open, Options: Delete On Close, Non-Directory File"), "FAIL")
    add("injected FSCTL under DeviceIoControl (misattributed)", inject(ev, "DeviceIoControl", "Control: FSCTL_GET_REPARSE_POINT"), "FAIL")
    add("injected FSCTL_SET_OBJECT_ID", inject(ev, "FileSystemControl", "Control: FSCTL_SET_OBJECT_ID"), "FAIL")
    add("injected unknown control code", inject(ev, "DeviceIoControl", "Control: 0x2d1400"), "FAIL")
    add("injected writable mapping", inject(ev, "CreateFileMapping", "SyncType: SyncTypeCreateSection, PageProtection: PAGE_READWRITE"), "FAIL")
    add("injected write by the host", inject(ev, "WriteFile", "Offset: 0", proc="sld_fullrun.exe"), "FAIL")
    # SLD-G2a-002 review (G2C-01..17): aliases of the source root, targets in Detail, binding, coverage, robustness
    src = ev["base"] + "\\Samples"
    drive, rest = src[:2], src[2:]
    def write_at(path, op="WriteFile", detail="Offset: 0, Length: 4", proc="SampleLibraryDudu.exe"):
        e = copy.deepcopy(ev); i = sentinel_row(e, "start") + 1
        r = list(e["rows"][i - 1]); r[ci(e, "Process Name")] = proc; r[ci(e, "Operation")] = op; r[ci(e, "Path")] = path; r[ci(e, "Detail")] = detail
        r[ci(e, "PID")] = "20"; r[ci(e, "Result")] = "SUCCESS"
        e["rows"].insert(i + 1, r); return e
    parts = rest.strip("\\").split("\\")
    short = drive + "\\" + "\\".join(parts[:-1] + [parts[-1][:6].upper() + "~1"]) + "\\a.wav"
    add("alias: stream on the source root", write_at(src + ":evil"), "FAIL")
    add("alias: index stream of the source root", write_at(src + ":$I30:$INDEX_ALLOCATION", op="SetBasicInformationFile", detail="CreationTime: 0"), "FAIL")
    add("alias: 8.3 short name", write_at(short), "FAIL")
    add("alias: UNC admin share", write_at("\\\\localhost\\" + drive[0] + "$" + rest + "\\a.wav"), "FAIL")
    add("alias: \\\\?\\UNC", write_at("\\\\?\\UNC\\localhost\\" + drive[0] + "$" + rest + "\\a.wav"), "FAIL")
    add("alias: GLOBALROOT device path", write_at("\\\\?\\GLOBALROOT\\Device\\HarddiskVolume3" + rest + "\\a.wav"), "FAIL")
    add("alias: device path", write_at("\\Device\\HarddiskVolume3" + rest + "\\a.wav"), "FAIL")
    add("alias: '..' into the sources", write_at(ev["base"] + "\\AppData\\..\\Samples\\a.wav"), "FAIL")
    add("alias: trailing dot", write_at(src + ".\\a.wav"), "FAIL")
    add("rename into the sources (target in Detail)", write_at(ev["base"] + "\\AppData\\x.tmp", op="SetRenameInformationFile", detail="ReplaceIfExists: True, FileName: " + src + "\\a.wav"), "FAIL")
    add("hard link into the sources (target in Detail)", write_at(ev["base"] + "\\AppData\\x.tmp", op="SetLinkInformationFile", detail="ReplaceIfExists: False, FileName: " + src + "\\new.wav"), "FAIL")
    add("two controls in Detail (the first is a write)", write_at(src + "\\a.wav", op="FileSystemControl", detail="Control: FSCTL_SET_ZERO_DATA, Note: Control: FSCTL_GET_REPARSE_POINT"), "FAIL")
    add("read-only mapping without PageProtection (cache sync)", write_at(src + "\\a.wav", op="CreateFileMapping", detail="SyncType: SyncTypeOther"), "PASS")
    add("duplicate column names", mut(ev, lambda e: (e.__setitem__("cols", e["cols"] + ["Operation"]), e.__setitem__("rows", [r + [r[ci(e, "Operation")]] for r in e["rows"]]))), "INVALID")
    leaf = ff.replace("/", "\\").split("\\")[-1].lower()
    add("a source file never in the capture (filtered)", mut(ev, lambda e: e.__setitem__("rows", [r for r in e["rows"] if not r[ci(e, "Path")].replace("/", "\\").lower().endswith("\\" + ff.replace("/", "\\").lower())])), "INVALID")
    add("writes filtered out (no sentinel WriteFile)", mut(ev, lambda e: e.__setitem__("rows", [r for r in e["rows"] if r[ci(e, "Operation")] != "WriteFile"])), "INVALID")
    def foreign_host(e):
        r = list(e["rows"][app_source_rows(e)[0]]); r[ci(e, "PID")] = "999999"; r[ci(e, "Process Name")] = "sld_fullrun.exe"
        r[ci(e, "Operation")] = "QueryBasicInformationFile"; r[ci(e, "Detail")] = ""
        e["rows"].insert(sentinel_row(e, "start") + 2, r)
    add("host-named records from another process", mut(ev, foreign_host), "INVALID")
    add("digest of another root", mut(ev, lambda e: e["before"].__setitem__("root", e["base"] + "\\Copy")), "INVALID")
    add("journal references not the digest's file ids", mut(ev, lambda e: e["us"].__setitem__("frns", {("%032x" % (900 + i)): r for i, r in enumerate(e["us"]["frns"].values())})), "INVALID")
    add("journal measured at the end differs", mut(ev, lambda e: e["ue"].__setitem__("journal_id_now", "78")), "INVALID")
    add("digest placeholder value with read_ok", mut(ev, lambda e: e["after"]["objects"][ff].__setitem__("security", "-")), "INVALID")
    add("digest bool as integer", mut(ev, lambda e: e["after"]["objects"][ff].__setitem__("size", True)), "INVALID")
    add("checker input that crashes a parser (Infinity)", (ev, {"raw_after": '{"objects": {"x": Infinity}}'}), "INVALID")
    return c


def main():
    real = len(sys.argv) > 1 and sys.argv[1] == "--real"
    if real:
        if len(sys.argv) != 9:
            print(__doc__); return 3
        ev = read_real(*sys.argv[2:9])
    else:
        ev = synthetic("C:\\n19b-ctl\\base")
    bad = 0
    with tempfile.TemporaryDirectory() as td:
        for n, (name, e, want, kw) in enumerate(controls(ev)):
            if isinstance(e, tuple):
                e, kw2 = e; kw = {**kw, **kw2}
            got, why = run(e, os.path.join(td, str(n)), **kw)
            ok = got == want
            bad += not ok
            print(f"{'ok  ' if ok else 'MISS'} {name}: expected {want}, got {got}" + ("" if ok and want == "PASS" else f"  [{why[0] if why else '-'}]"))
    print(f"{'real' if real else 'synthetic'} evidence: {bad} control(s) not caught")
    return 1 if bad else 0


if __name__ == "__main__":
    sys.exit(main())
