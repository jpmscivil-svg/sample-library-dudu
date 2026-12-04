#!/usr/bin/env python3
"""N19 §6 B - controlled Windows source-protection run: the decision (design D2 4.6; review B1-02/-14/-22/-23).

    n19b_check.py <base> <procmon.csv> <digest-before.json> <digest-after.json> <usn.json> <out dir> [env.txt]

ALLOWLISTS - every one must hold, else FAIL; the run is INVALID (not PASS) when the evidence is incomplete:
  1. Change journal (sld_fullrun --n19b-usn-end): zero records whose file OR PARENT reference is a source object
     (the set grows with objects created during the run), except records whose reason is exactly CLOSE.
     INVALID: journal id changed, records purged, journal unreadable.
  2. Every operation by an app process (sld_fullrun.exe, SampleLibraryDudu.exe - workers included) on a path under the
     source root is one of READ_OPS; a CreateFile there has
       - a Desired Access made only of READ_ACCESS names (Execute/Traverse and Generic Execute on directories only),
       - Disposition = Open, and no "Delete On Close" option.
     Anything else (unknown operation, unknown access name) FAILS: the list is an allowlist.
     INVALID: no app process in the capture, or the tail sentinel (the session's last act) is missing.
  3. Digests (sld_fullrun --n19b-digest): every object equal before and after - content SHA-256, size, creation/write/
     change times, attributes, file id, link count, named streams + SHA-256, security descriptor, object id, EA size,
     reparse tag, 8.3 name; no object added or removed. LastAccess is reported separately (reads may update it under
     the recorded policy; the app never writes it - that would need FILE_WRITE_ATTRIBUTES, a write).
Other processes (antivirus, indexer, System) touching the sources are LISTED for diagnosis; they never excuse a record of
criterion 1, which covers every process.
"""
import csv, hashlib, json, os, re, sys

APP_PROCS = {"sld_fullrun.exe", "samplelibrarydudu.exe"}
READ_ACCESS = {"Generic Read", "Read Data/List Directory", "Read Attributes", "Read EA", "Read Control", "Synchronize"}
DIR_ONLY_ACCESS = {"Execute/Traverse", "Generic Execute"}
READ_OPS = {
    "CreateFile", "CloseFile", "ReadFile", "QueryDirectory", "QueryOpen", "QueryBasicInformationFile",
    "QueryStandardInformationFile", "QueryNetworkOpenInformationFile", "QueryAllInformationFile",
    "QueryAttributeTagFile", "QueryIdInformation", "QueryIdBothDirectoryInformation", "QueryNameInformationFile",
    "QueryNormalizedNameInformationFile", "QueryFileInternalInformationFile", "QueryEaInformationFile", "QueryEAFile",
    "QuerySecurityFile", "QueryStreamInformationFile", "QueryCompressionInformationFile", "QueryPositionInformationFile",
    "QueryAttributeInformationVolume", "QueryInformationVolume", "QuerySizeInformationVolume", "QueryFullSizeInformationVolume",
    "QueryRemoteProtocolInformation", "QueryStatInformationFile", "QueryCaseSensitiveInformationFile", "QueryHardLinkInformation",
    "QueryLinks", "QueryIdGlobalTxDirectoryInformation", "QueryDeviceInformationVolume", "QueryObjectIdInformationVolume",
    "NotifyChangeDirectory", "LockFile", "UnlockFileSingle", "UnlockFileAll", "IRP_MJ_CLOSE", "IRP_MJ_CLEANUP",
    "FASTIO_ACQUIRE_FOR_SECTION_SYNCHRONIZATION", "FASTIO_RELEASE_FOR_SECTION_SYNCHRONIZATION", "FASTIO_ACQUIRE_FOR_CC_FLUSH",
    "FASTIO_RELEASE_FOR_CC_FLUSH", "FASTIO_QUERY_OPEN", "FASTIO_READ", "FASTIO_NETWORK_QUERY_OPEN", "CreateFileMapping"}
FSCTL_READ = re.compile(r'Control: FSCTL_(GET_OBJECT_ID|GET_REPARSE_POINT|GET_RETRIEVAL_POINTERS|QUERY_ALLOCATED_RANGES|'
                        r'GET_NTFS_FILE_RECORD|FILESYSTEM_GET_STATISTICS|GET_INTEGRITY_INFORMATION|QUERY_FILE_SYSTEM_RECOVERY|'
                        r'GET_COMPRESSION|READ_FILE_USN_DATA|QUERY_ON_DISK_VOLUME_INFO|GET_VOLUME_BITMAP|GET_NTFS_VOLUME_DATA|'
                        r'IS_VOLUME_DIRTY|QUERY_PERSISTENT_VOLUME_STATE|GET_EXTERNAL_BACKING|QUERY_USN_JOURNAL|FILE_TYPE_NOTIFICATION)\b')


# read-only DEVICE queries seen on a source handle (volume / device identification); nothing here changes anything
IOCTL_READ = re.compile(r'Control: IOCTL_(MOUNTDEV_QUERY_DEVICE_NAME|MOUNTDEV_QUERY_UNIQUE_ID|MOUNTDEV_QUERY_STABLE_GUID|'
                        r'STORAGE_QUERY_PROPERTY|STORAGE_GET_DEVICE_NUMBER|VOLUME_GET_VOLUME_DISK_EXTENTS|DISK_GET_DRIVE_GEOMETRY(_EX)?)\b')


def norm(p):
    p = p.replace("/", "\\")
    if p.startswith("\\\\?\\"):
        p = p[4:]
    return p.rstrip("\\").lower()


def sha256(path):
    h = hashlib.sha256()
    with open(path, "rb") as f:
        for b in iter(lambda: f.read(1 << 20), b""):
            h.update(b)
    return h.hexdigest()


def access_ok(acc, is_dir):
    names = [a.strip() for a in acc.split(",") if a.strip()]
    if not names:
        return False, "no desired access recorded"
    for n in names:
        if n in READ_ACCESS:
            continue
        if n in DIR_ONLY_ACCESS and is_dir:
            continue
        return False, n
    return True, ""


def check_procmon(csvfile, src_root):
    src = norm(src_root)
    seen, sentinel, offences, others, ops = set(), False, [], {}, {}
    with open(csvfile, encoding="utf-8-sig", errors="replace", newline="") as f:
        for row in csv.DictReader(f):
            name = (row.get("Process Name") or "").lower()
            path = row.get("Path") or ""; op = row.get("Operation") or ""; detail = row.get("Detail") or ""
            if name in APP_PROCS:
                seen.add(name)
                if path.lower().endswith("zz-monitor-tail-sentinel.txt"):
                    sentinel = True
            p = norm(path)
            if not (p == src or p.startswith(src + "\\")):
                continue
            if name not in APP_PROCS:
                key = f"{name} {op}"; others[key] = others.get(key, 0) + 1
                continue
            ops[op] = ops.get(op, 0) + 1
            where = f"{name} {op} {path} [{row.get('Result')}] {detail}"
            if op == "FileSystemControl" or op == "DeviceIoControl":
                if not (FSCTL_READ.search(detail) or (op == "DeviceIoControl" and IOCTL_READ.search(detail))):
                    offences.append("control not on the read-only list: " + where)
                continue
            if op not in READ_OPS:
                offences.append("operation not on the read-only list: " + where)
                continue
            if op == "CreateFile":
                acc = re.search(r'Desired Access: (.*?)(?:, Disposition:|$)', detail)
                disp = re.search(r'Disposition: (\w+)', detail)
                opts = re.search(r'Options: (.*?)(?:, Attributes:|, ShareMode:|$)', detail)
                # Procmon writes "Options: Directory, ..." (or "Directory File"); never "Non-Directory File"
                otoks = [t.strip() for t in (opts.group(1) if opts else "").split(",")]
                is_dir = any(t in ("Directory", "Directory File") for t in otoks) and "Non-Directory File" not in otoks
                ok, bad = access_ok(acc.group(1) if acc else "", is_dir)
                if not ok:
                    offences.append(f"desired access '{bad}': " + where)
                if not disp or disp.group(1) != "Open":
                    offences.append("disposition not Open: " + where)
                if opts and "Delete On Close" in opts.group(1):
                    offences.append("delete on close: " + where)
            if op == "CreateFileMapping" and re.search(r'PageProtection: [^,]*(READWRITE|WRITECOPY)', detail):
                offences.append("writable mapping: " + where)
    return {"app_processes_seen": sorted(seen), "tail_sentinel_seen": sentinel, "app_operations_on_sources": ops,
            "offences": offences, "other_processes_on_sources": others}


def compare_digests(before, after):
    b, a = before["objects"], after["objects"]
    diffs = []
    for rel in sorted(set(b) | set(a)):
        if rel not in a:
            diffs.append(f"removed: {rel}"); continue
        if rel not in b:
            diffs.append(f"added: {rel}"); continue
        for k in sorted(set(b[rel]) | set(a[rel])):
            if b[rel].get(k) != a[rel].get(k):
                diffs.append(f"{rel}: {k} {b[rel].get(k)} -> {a[rel].get(k)}")
    la_b, la_a = before.get("last_access", {}), after.get("last_access", {})
    la_changed = sorted(r for r in la_b if la_a.get(r) != la_b.get(r))
    return diffs, la_changed, len(b)


def main():
    if len(sys.argv) < 7:
        print(__doc__); return 3
    base, csvfile, fb, fa, fu, out = sys.argv[1:7]
    envtxt = open(sys.argv[7], encoding="utf-8", errors="replace").read() if len(sys.argv) > 7 else ""
    os.makedirs(out, exist_ok=True)
    src_root = os.path.join(base, "Samples")
    before, after, usn = (json.load(open(x, encoding="utf-8")) for x in (fb, fa, fu))
    pm = check_procmon(csvfile, src_root)
    diffs, la_changed, objects = compare_digests(before, after)
    invalid = []
    if usn.get("verdict") == "INVALID":
        invalid.append("change journal: " + usn.get("reason", "?"))
    if not pm["app_processes_seen"]:
        invalid.append("no app process in the capture")
    if not pm["tail_sentinel_seen"]:
        invalid.append("the session's tail sentinel is not in the capture (capture incomplete)")
    fails = []
    if usn.get("verdict") == "FAIL":
        fails.append(f"change journal: {usn.get('offending')} record(s) on source objects")
    if pm["offences"]:
        fails.append(f"access: {len(pm['offences'])} operation(s) outside the read-only allowlist")
    if diffs:
        fails.append(f"digests: {len(diffs)} difference(s)")
    verdict = "INVALID" if invalid else ("FAIL" if fails else "PASS")
    rep = {"verdict": verdict, "invalid": invalid, "fails": fails, "source_objects": objects,
           "journal": {k: usn.get(k) for k in ("journal_id", "start_usn", "end_usn", "records_read", "offending", "close_only")},
           "journal_records_touching_sources": usn.get("records_touching_sources", []),
           "procmon": pm, "digest_differences": diffs, "last_access_changed": la_changed,
           "environment": envtxt,
           "inputs_sha256": {os.path.basename(x): sha256(x) for x in (csvfile, fb, fa, fu)}, "checker_sha256": sha256(__file__)}
    with open(os.path.join(out, "n19b-report.json"), "w", encoding="utf-8") as f:
        json.dump(rep, f, indent=1)
    lines = [f"N19 B verdict: {verdict}", f"source objects: {objects}",
             f"journal: {rep['journal']}", f"app processes: {pm['app_processes_seen']}",
             f"app operations on sources: {pm['app_operations_on_sources']}",
             f"other processes on sources (diagnostic): {pm['other_processes_on_sources']}",
             f"LastAccess changed on {len(la_changed)} object(s) (reported, not a modification)"]
    lines += [f"INVALID: {x}" for x in invalid] + [f"FAIL: {x}" for x in fails]
    lines += ["  " + x for x in pm["offences"][:50]] + ["  " + x for x in diffs[:50]]
    open(os.path.join(out, "n19b-report.txt"), "w", encoding="utf-8").write("\n".join(lines) + "\n")
    print("\n".join(lines))
    return 0 if verdict == "PASS" else (2 if verdict == "INVALID" else 1)


if __name__ == "__main__":
    sys.exit(main())
