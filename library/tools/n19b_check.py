#!/usr/bin/env python3
"""N19 §6 B - controlled Windows source-protection run: the decision (design D2 4.6; review B1-02/-14/-22/-23;
SLD-G2a-002: FAIL-CLOSED - PASS only on complete, coherent evidence of THIS run).

    n19b_check.py <base> <procmon.csv> <digest-before.json> <digest-after.json> <usn-start.json> <usn-end.json>
                  <manifest.json> <out dir> [env.txt]

Verdicts: PASS (every criterion holds on complete evidence), FAIL (a criterion is violated), INVALID (the evidence is
absent, partial, malformed, or not this run's - never PASS). Exit codes 0 / 1 / 2; 3 = usage.

EVIDENCE (INVALID unless all hold)
  M. Manifest (written by --n19b-setup BEFORE monitoring): a 32-hex run id, the source root (must be <base>\\Samples),
     a nonempty object list whose length is object_count.
  D. Digests before AND after: same run id, platform "windows", every object of the manifest present before (the
     inventory before IS the manifest), each with every field of its kind and read_ok true (no "error"); last_access
     keyed exactly like objects. Objects added/removed after the run are a FAIL (criterion 3), not INVALID.
  J. Journal: usn-start has the run id, a numeric journal id, start USN and one file reference per distinct file id of
     the digest; usn-end has verdict exactly PASS or FAIL, the same run id / journal id / start USN, end USN > start,
     records_read > 0 (the session writes the data root on the same volume), and typed records whose counts agree with
     offending / close_only (CLOSE-only = reason 0x80000000). Its own verdict INVALID (id changed, purged, unreadable)
     or any other value is INVALID here.
  P. Process Monitor CSV: the columns Process Name, PID, Operation, Path, Result, Detail; no malformed row (missing or
     extra fields); the run's start and end sentinels (<base>\\zz-n19b-start-<id>.txt / -end-<id>.txt, written by
     sld_fullrun.exe) present, start before end; the host (sld_fullrun.exe) AND a worker (SampleLibraryDudu.exe)
     operated on the sources, with ReadFile > 0 by the workers; no app operation on the sources outside the sentinels;
     no app record whose path is an unresolved device path (\\Device\\HarddiskVolumeN - not attributable).

CRITERIA (FAIL when violated)
  1. Change journal: zero records on source objects (file OR parent reference; grown transitively) other than CLOSE.
  2. Every operation by an app process (sld_fullrun.exe, SampleLibraryDudu.exe) on a path under the source root is on
     READ_OPS; CreateFile has a Desired Access of READ_ACCESS names only (Execute/Traverse, Generic Execute on
     directories only), Disposition Open, no Delete On Close; FileSystemControl only FSCTL_READ codes, DeviceIoControl
     only IOCTL_READ codes (each attributed by its own operation); CreateFileMapping never writable. Allowlist: anything
     unknown fails.
  3. Digests: every object equal before and after (content, size, times, attributes, file id, links, streams, security,
     object id, EA size, reparse tag, 8.3 name); none added or removed. LastAccess is reported apart (reads may update
     it under the recorded policy; the app never writes it).
Other processes on the sources are listed for diagnosis; they never excuse a journal record (criterion 1 covers all).
"""
import csv, hashlib, json, math, ntpath, os, re, sys

csv.field_size_limit(min(sys.maxsize, 2 ** 31 - 1))

APP_PROCS = {"sld_fullrun.exe", "samplelibrarydudu.exe"}
HOST, WORKER = "sld_fullrun.exe", "samplelibrarydudu.exe"
REQUIRED_COLUMNS = ("Process Name", "PID", "Operation", "Path", "Result", "Detail")
READ_ACCESS = {"Generic Read", "Read Data/List Directory", "Read Attributes", "Read EA", "Read Control", "Synchronize"}
DIR_ONLY_ACCESS = {"Execute/Traverse", "Generic Execute"}
# conservative: queries, reads, opens/closes and their cache-manager plumbing. No lock, no set, no write.
READ_OPS = {
    "CreateFile", "CloseFile", "ReadFile", "QueryDirectory", "QueryOpen", "QueryBasicInformationFile",
    "QueryStandardInformationFile", "QueryNetworkOpenInformationFile", "QueryAllInformationFile",
    "QueryAttributeTagFile", "QueryIdInformation", "QueryIdBothDirectoryInformation", "QueryNameInformationFile",
    "QueryNormalizedNameInformationFile", "QueryFileInternalInformationFile", "QueryEaInformationFile", "QueryEAFile",
    "QuerySecurityFile", "QueryStreamInformationFile", "QueryCompressionInformationFile", "QueryPositionInformationFile",
    "QueryAttributeInformationVolume", "QueryInformationVolume", "QuerySizeInformationVolume", "QueryFullSizeInformationVolume",
    "QueryRemoteProtocolInformation", "QueryStatInformationFile", "QueryCaseSensitiveInformationFile", "QueryHardLinkInformation",
    "QueryLinks", "QueryIdGlobalTxDirectoryInformation", "QueryDeviceInformationVolume", "QueryObjectIdInformationVolume",
    "NotifyChangeDirectory", "IRP_MJ_CLOSE", "IRP_MJ_CLEANUP",
    "FASTIO_ACQUIRE_FOR_SECTION_SYNCHRONIZATION", "FASTIO_RELEASE_FOR_SECTION_SYNCHRONIZATION", "FASTIO_ACQUIRE_FOR_CC_FLUSH",
    "FASTIO_RELEASE_FOR_CC_FLUSH", "FASTIO_QUERY_OPEN", "FASTIO_READ", "FASTIO_NETWORK_QUERY_OPEN", "CreateFileMapping"}
# read-only FILE SYSTEM controls (operation FileSystemControl)
FSCTL_READ = re.compile(r'^FSCTL_(GET_OBJECT_ID|GET_REPARSE_POINT|GET_RETRIEVAL_POINTERS|QUERY_ALLOCATED_RANGES|'
                        r'GET_NTFS_FILE_RECORD|FILESYSTEM_GET_STATISTICS|GET_INTEGRITY_INFORMATION|QUERY_FILE_SYSTEM_RECOVERY|'
                        r'GET_COMPRESSION|READ_FILE_USN_DATA|QUERY_ON_DISK_VOLUME_INFO|GET_VOLUME_BITMAP|GET_NTFS_VOLUME_DATA|'
                        r'IS_VOLUME_DIRTY|QUERY_PERSISTENT_VOLUME_STATE|GET_EXTERNAL_BACKING|QUERY_USN_JOURNAL)$')
# read-only DEVICE queries (operation DeviceIoControl): volume / device identification
IOCTL_READ = re.compile(r'^IOCTL_(MOUNTDEV_QUERY_DEVICE_NAME|MOUNTDEV_QUERY_UNIQUE_ID|MOUNTDEV_QUERY_STABLE_GUID|'
                        r'STORAGE_QUERY_PROPERTY|STORAGE_GET_DEVICE_NUMBER|VOLUME_GET_VOLUME_DISK_EXTENTS|DISK_GET_DRIVE_GEOMETRY(_EX)?)$')
# G2C-09: the control is the FIRST token of Detail ("Control: NAME ..."), matched whole - never a later token
CONTROL_NAME = re.compile(r'^\s*Control: ([^\s,]+)')
FILENAME_IN_DETAIL = re.compile(r'(?:^|, )(?:FileName|NewName|LinkName|Target): (.+?)(?=, [A-Z][A-Za-z]+: |$)')
SRC_HOLDER = [""]                                     # the run's normalised source root (set by decide)
SHORT_COMPONENT = re.compile(r'^([^~]{1,6})~\d+(\..{0,3})?$')
DIGEST_FIELDS_DIR = ("kind", "size", "created", "written", "changed", "attributes", "file_id", "links", "reparse_tag",
                     "object_id", "ea_size", "streams", "security", "short_name", "read_ok")
DIGEST_FIELDS_FILE = DIGEST_FIELDS_DIR + ("sha256",)
HEX64 = re.compile(r'^[0-9a-f]{64}$')
RUN_ID = re.compile(r'^[0-9a-f]{32}$')
DIGITS = re.compile(r'^[0-9]+$')
USN_REASON_CLOSE = 0x80000000


def norm(p):
    """One canonical spelling of a Windows path for attribution (G2C-01): '/' -> '\\'; the \\?\\ and \\??\\ prefixes;
    \\?\\UNC\\s\\x -> \\\\s\\x; \\?\\GLOBALROOT\\Device\\... -> \\device\\...; '.' and '..' resolved; a stream suffix
    (name:stream[:type]) and trailing dots/spaces of each component dropped (Windows ignores them); lower case."""
    p = (p or "").replace("/", "\\")
    low = p.lower()
    if low.startswith("\\\\?\\unc\\"):
        p = "\\\\" + p[8:]
    elif low.startswith("\\\\?\\globalroot\\"):
        p = p[len("\\\\?\\globalroot"):]
    elif low.startswith("\\\\.\\globalroot\\"):
        p = p[len("\\\\.\\globalroot"):]
    else:
        for pre in ("\\\\?\\", "\\??\\", "\\\\.\\"):
            if p.startswith(pre):
                p = p[len(pre):]
                break
    unc = p.startswith("\\\\")
    parts = [x for x in p.split("\\") if x != ""]
    out = []
    for i, c in enumerate(parts):
        if not (i == 0 and len(c) == 2 and c[1] == ":"):
            c = c.split(":", 1)[0]                    # name:stream -> name
        c = c.rstrip(". ") if c not in (".", "..") else c
        if c in ("", "."):
            continue
        if c == "..":
            if len(out) > (2 if unc else 1):
                out.pop()
            continue
        out.append(c)
    r = ("\\\\" if unc else ("\\" if p.startswith("\\") else "")) + "\\".join(out)
    return r.lower()


def under(p, root):
    return p == root or p.startswith(root + "\\")


def _short_match(part, long_part):
    m = SHORT_COMPONENT.match(part)
    if not m:
        return False
    stem = re.sub(r'[^0-9a-z]', '', long_part.split(".")[0].lower())
    return stem.startswith(re.sub(r'[^0-9a-z]', '', m.group(1).lower()))


def skeleton(rel):
    return "".join(ch for ch in rel if ch.isascii() and ch != "?")


def source_alias(p, src):
    """G2C-01/G2C-13: True when p may name an object under src through another spelling: an 8.3 short component, a
    device path (\\device\\harddiskvolumeN\\...), a UNC or admin share. Conservative: such a path is treated as a source."""
    sp = src.split("\\")                                # ['d:', 'a', ..., 'samples']
    pp = p.split("\\")
    def match_from(parts, ref):
        if len(parts) < len(ref):
            return False
        return all(a == b or _short_match(a, b) for a, b in zip(parts, ref))
    if pp and len(pp[0]) == 2 and pp[0][1] == ":" and pp[0] == sp[0] and match_from(pp, sp):
        return True                                   # same drive, a short component somewhere
    rest = None
    if p.startswith("\\device\\") and len(pp) > 3:
        rest = pp[3:]                                 # '', 'device', 'harddiskvolumeN', ...
    elif p.startswith("\\\\") and len(pp) > 4:
        share = pp[3]
        rest = pp[4:]
        if re.match(r'^[a-z]\$$', share) and share[0] != sp[0][0]:
            return False                              # another drive's admin share
    if rest is None:
        return False
    return match_from(rest, sp[1:])


def sha256(path):
    h = hashlib.sha256()
    with open(path, "rb") as f:
        for b in iter(lambda: f.read(1 << 20), b""):
            h.update(b)
    return h.hexdigest()


def load_json(path, label, invalid):
    try:
        with open(path, encoding="utf-8") as f:
            v = json.load(f)
    except Exception as e:  # absent, unreadable, not JSON
        invalid.append(f"{label}: unreadable ({type(e).__name__})")
        return None
    if not isinstance(v, dict):
        invalid.append(f"{label}: not a JSON object")
        return None
    return v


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


# ------------------------------------------------------------------------------------------------------------ manifest
def check_manifest(man, base, invalid):
    if man is None:
        return None, set()
    rid = man.get("run_id")
    if not isinstance(rid, str) or not RUN_ID.match(rid):
        invalid.append("manifest: no valid run id")
        rid = None
    objs = man.get("objects")
    if not isinstance(objs, list) or not objs or not all(isinstance(o, str) and o for o in objs):
        invalid.append("manifest: the expected inventory is empty or malformed")
        objs = []
    if man.get("object_count") != len(objs) or len(set(objs)) != len(objs):
        invalid.append("manifest: object_count does not match its object list")
    if norm(man.get("source_root")) != norm(os.path.join(base, "Samples")):
        invalid.append(f"manifest: source root {man.get('source_root')!r} is not this run's ({os.path.join(base, 'Samples')})")
    return rid, set(objs)


# ------------------------------------------------------------------------------------------------------------- digests
def check_digest(d, label, rid, invalid):
    if d is None:
        return {}
    if rid and d.get("run_id") != rid:
        invalid.append(f"{label}: run id {d.get('run_id')!r} is not this run's")
    if norm(d.get("root")) != SRC_HOLDER[0]:
        invalid.append(f"{label}: digest root {d.get('root')!r} is not this run's source root")
    if d.get("platform") != "windows":
        invalid.append(f"{label}: platform {d.get('platform')!r} (the N19 B evidence is NTFS / Windows)")
    objs = d.get("objects")
    if not isinstance(objs, dict) or not objs:
        invalid.append(f"{label}: no objects")
        return {}
    la = d.get("last_access")
    if not isinstance(la, dict) or set(la) != set(objs):
        invalid.append(f"{label}: last_access is not keyed like objects")
    bad = []
    for rel, o in objs.items():
        if not isinstance(o, dict):
            bad.append(f"{rel}: not an object"); continue
        if "error" in o or o.get("read_ok") is not True:
            bad.append(f"{rel}: digest read failed ({o.get('error', 'read_ok not true')})"); continue
        kind = o.get("kind")
        need = DIGEST_FIELDS_FILE if kind == "file" else DIGEST_FIELDS_DIR if kind == "dir" else None
        if need is None:
            bad.append(f"{rel}: unknown kind {kind!r}"); continue
        miss = [k for k in need if k not in o]
        if miss:
            bad.append(f"{rel}: missing {miss}"); continue
        if kind == "file" and not (isinstance(o["sha256"], str) and HEX64.match(o["sha256"])):
            bad.append(f"{rel}: no content digest"); continue
        # G2C-11: no failure placeholder with read_ok true; integers are integers (not bool / float / NaN)
        if o.get("security") in ("-", "", None) or o.get("streams") in ("-", None) or (kind == "file" and o.get("streams") == ""):
            bad.append(f"{rel}: a failure placeholder in a field"); continue
        if any(not (isinstance(o.get(k), int) and not isinstance(o.get(k), bool)) for k in ("size", "created", "written", "changed", "attributes", "links", "reparse_tag", "ea_size")) or o.get("ea_size", 0) < 0:
            bad.append(f"{rel}: a numeric field is missing, not an integer or a failure value"); continue
        if not isinstance(o.get("file_id"), str) or ":" not in o["file_id"]:
            bad.append(f"{rel}: no file id")
    if bad:
        invalid.append(f"{label}: {len(bad)} object(s) without a complete digest: " + "; ".join(bad[:5]))
    return objs


def compare_digests(before, after):
    b, a = before.get("objects") or {}, after.get("objects") or {}
    diffs = []
    for rel in sorted(set(b) | set(a)):
        if rel not in a:
            diffs.append(f"removed: {rel}"); continue
        if rel not in b:
            diffs.append(f"added: {rel}"); continue
        for k in sorted(set(b[rel]) | set(a[rel])):
            if b[rel].get(k) != a[rel].get(k):
                diffs.append(f"{rel}: {k} {b[rel].get(k)} -> {a[rel].get(k)}")
    la_b, la_a = before.get("last_access") or {}, after.get("last_access") or {}
    la_changed = sorted(r for r in la_b if la_a.get(r) != la_b.get(r))
    return diffs, la_changed


# ------------------------------------------------------------------------------------------------------------- journal
def check_journal(us, ue, rid, distinct_ids, invalid):
    """returns the number of offending records (criterion 1) or None"""
    if us is None or ue is None:
        return None
    if rid and us.get("run_id") != rid:
        invalid.append(f"journal start: run id {us.get('run_id')!r} is not this run's")
    for k in ("journal_id", "start_usn", "lowest_valid_usn"):
        if not (isinstance(us.get(k), str) and DIGITS.match(us[k])):
            invalid.append(f"journal start: {k} missing or not numeric")
    frns = us.get("frns")
    if not isinstance(frns, dict) or not frns or any(not k for k in frns):
        invalid.append("journal start: no source file references")
    elif distinct_ids is not None and set(k.lower() for k in frns) != distinct_ids:
        invalid.append(f"journal start: its {len(frns)} file references are not the digest's {len(distinct_ids)} file ids (G2C-05)")
    v = ue.get("verdict")
    if v == "INVALID":
        invalid.append("change journal: " + str(ue.get("reason", "?")))
        return None
    if v not in ("PASS", "FAIL"):
        invalid.append(f"change journal: verdict {v!r} (absent or unknown)")
        return None
    ok = True
    if rid and ue.get("run_id") != rid:
        invalid.append(f"journal end: run id {ue.get('run_id')!r} is not this run's"); ok = False
    if ue.get("journal_id") != us.get("journal_id") or ue.get("start_usn") != us.get("start_usn"):
        invalid.append("journal end: journal id / start USN differ from the start"); ok = False
    if ue.get("journal_id_now") != us.get("journal_id"):          # G2C-15: measured at the end, not copied
        invalid.append("journal end: the journal measured at the end is not the one the run started on"); ok = False
    try:
        start, end = int(ue.get("start_usn")), int(ue.get("end_usn"))
        if end <= start:
            invalid.append("journal end: end USN is not after the start"); ok = False
    except (TypeError, ValueError):
        invalid.append("journal end: start/end USN missing or not numeric"); ok = False; start = end = None
    rr, off, co, recs = ue.get("records_read"), ue.get("offending"), ue.get("close_only"), ue.get("records_touching_sources")
    if not (isinstance(rr, int) and not isinstance(rr, bool) and rr > 0):
        invalid.append("journal end: records_read missing or zero (the session's own writes must be in the journal)"); ok = False
    if not (isinstance(off, int) and isinstance(co, int) and isinstance(recs, list)):
        invalid.append("journal end: offending / close_only / records missing"); return None
    n_off = n_co = 0
    for r in recs:
        if not (isinstance(r, dict) and isinstance(r.get("reason"), int) and isinstance(r.get("close_only"), bool)
                and isinstance(r.get("usn"), str) and DIGITS.match(r["usn"]) and isinstance(r.get("frn"), str) and isinstance(r.get("name"), str)):
            invalid.append("journal end: a malformed record"); return None
        if r["close_only"] != (r["reason"] == USN_REASON_CLOSE):
            invalid.append("journal end: a record's close_only disagrees with its reason"); return None
        if start is not None and int(r["usn"]) < start:
            invalid.append("journal end: a record before the run's start"); return None
        n_off += not r["close_only"]; n_co += r["close_only"]
    if (n_off, n_co) != (off, co) or (v == "PASS") != (off == 0) or len(recs) > rr:
        invalid.append("journal end: counts / verdict incoherent with its records"); return None
    return off if ok else None


# ------------------------------------------------------------------------------------------------------------- procmon
def check_procmon(csvfile, base, rid, invalid, expected_files=()):
    src = norm(os.path.join(base, "Samples"))
    start_s = norm(os.path.join(base, f"zz-n19b-start-{rid}.txt")) if rid else None
    end_s = norm(os.path.join(base, f"zz-n19b-end-{rid}.txt")) if rid else None
    seen, offences, others, ops, controls, pids = set(), [], {}, {}, {}, {}
    malformed, aliases, outside, rows, undecodable = [], [], 0, 0, 0
    host_pid, foreign_host, sentinel_writes, seen_rel, seen_skel = None, 0, set(), set(), set()
    host_ops = worker_ops = worker_reads = 0
    start_at = end_at = None
    try:
        f = open(csvfile, encoding="utf-8-sig", errors="replace", newline="")
    except Exception as e:
        invalid.append(f"procmon: unreadable ({type(e).__name__})")
        return None
    with f:
        try:
            rd = csv.DictReader(f)
            cols = rd.fieldnames or []
            missing = [c for c in REQUIRED_COLUMNS if c not in cols]
            if missing:
                invalid.append(f"procmon: columns missing {missing}")
                return None
            if len(set(cols)) != len(cols):
                invalid.append("procmon: duplicate column names (G2C-08)")
                return None
            for i, row in enumerate(rd):
                rows += 1
                if None in row or any(row.get(c) is None for c in REQUIRED_COLUMNS) or not row["Operation"] or not row["Process Name"]:
                    malformed.append(i + 2); continue
                if "\ufffd" in row["Path"]:
                    undecodable += 1
                name = row["Process Name"].lower(); path = row["Path"]; op = row["Operation"]; detail = row["Detail"]
                p = norm(path)
                if name in APP_PROCS:
                    seen.add(name); pids.setdefault(name, set()).add(row["PID"])
                    # G2C-07: a sentinel counts only as the host's successful create/write; the host is ONE process
                    if name == HOST and start_s and p == start_s and row["Result"] == "SUCCESS" and op in ("CreateFile", "WriteFile"):
                        if start_at is None and op == "CreateFile":
                            start_at = rows; host_pid = row["PID"]
                        if op == "WriteFile":
                            sentinel_writes.add("start")
                    if name == HOST and end_s and p == end_s and row["Result"] == "SUCCESS" and op in ("CreateFile", "WriteFile"):
                        if end_at is None and op == "CreateFile":
                            end_at = rows
                        if op == "WriteFile":
                            sentinel_writes.add("end")
                    # G2C-02: a rename / link / target named in Detail is attributed like a path
                    for tgt in FILENAME_IN_DETAIL.findall(detail):
                        t = norm(tgt.strip())
                        if under(t, src) or source_alias(t, src):
                            offences.append(f"names a source object as a target ({op}): {name} {path} [{row['Result']}] {detail}")
                aliased = False
                if not under(p, src):
                    if name in APP_PROCS and source_alias(p, src):
                        aliased = True                           # G2C-01: another spelling of a source path
                    else:
                        continue
                if name not in APP_PROCS:
                    key = f"{name} {op}"; others[key] = others.get(key, 0) + 1
                    continue
                if start_at is None or end_at is not None:
                    outside += 1
                ops[op] = ops.get(op, 0) + 1
                if aliased:
                    aliases.append(f"{name} {op} {path}")
                if name == HOST:
                    host_ops += 1
                    if host_pid is not None and row["PID"] != host_pid:
                        foreign_host += 1
                else:
                    worker_ops += 1; worker_reads += op == "ReadFile"
                if under(p, src) and p != src:
                    seen_rel.add(p[len(src) + 1:]); seen_skel.add(skeleton(p[len(src) + 1:]))
                where = f"{name} {op} {path} [{row['Result']}] {detail}"
                if not row["Result"]:
                    malformed.append(i + 2)
                if op in ("FileSystemControl", "DeviceIoControl"):
                    c = CONTROL_NAME.match(detail); cname = c.group(1) if c else "?"
                    controls[f"{op} {cname}"] = controls.get(f"{op} {cname}", 0) + 1
                    ok = bool(c) and (FSCTL_READ.match(cname) if op == "FileSystemControl" else IOCTL_READ.match(cname))
                    if not ok:
                        offences.append("control not on the read-only list for its operation: " + where)
                    continue
                if op not in READ_OPS:
                    offences.append("operation not on the read-only list: " + where)
                    continue
                if op == "CreateFile":
                    acc = re.search(r'Desired Access: (.*?)(?:, Disposition:|$)', detail)
                    disp = re.search(r'Disposition: (\w+)', detail)
                    opts = re.search(r'Options: (.*?)(?:, Attributes:|, ShareMode:|$)', detail)
                    otoks = [t.strip() for t in (opts.group(1) if opts else "").split(",")]
                    is_dir = any(t in ("Directory", "Directory File") for t in otoks) and "Non-Directory File" not in otoks
                    ok, bad = access_ok(acc.group(1) if acc else "", is_dir)
                    if not ok:
                        offences.append(f"desired access '{bad}': " + where)
                    if not disp or disp.group(1) != "Open":
                        offences.append("disposition not Open: " + where)
                    if opts and "Delete On Close" in opts.group(1):
                        offences.append("delete on close: " + where)
                if op == "CreateFileMapping" and re.search(r'PageProtection: [^,]*(READWRITE|WRITECOPY|EXECUTE_WRITECOPY)', detail):
                    offences.append("writable mapping: " + where)    # G2C-12: SyncTypeOther (no PageProtection) is a cache sync
        except csv.Error as e:
            invalid.append(f"procmon: malformed CSV ({type(e).__name__}: {e})")
            return None
    if rows == 0:
        invalid.append("procmon: the capture is empty")
    if malformed:
        invalid.append(f"procmon: {len(malformed)} malformed record(s) (first at CSV line {malformed[0]})")
    if start_at is None:
        invalid.append("procmon: this run's start sentinel is not in the capture")
    if end_at is None:
        invalid.append("procmon: this run's end sentinel is not in the capture (capture incomplete)")
    if start_at is not None and end_at is not None and end_at < start_at:
        invalid.append("procmon: the end sentinel precedes the start sentinel")
    if HOST not in seen or WORKER not in seen:
        invalid.append(f"procmon: process coverage incomplete (seen {sorted(seen)}; need the host and a worker)")
    if host_ops == 0:
        invalid.append("procmon: no host operation on the sources (wrong root or a filtered capture)")
    if worker_reads == 0:
        invalid.append("procmon: no worker ReadFile on the sources (wrong root or a filtered capture)")
    if outside:
        invalid.append(f"procmon: {outside} app operation(s) on the sources outside this run's sentinels")
    if sentinel_writes != {"start", "end"}:
        invalid.append("procmon: the host's writes to its sentinels are not in the capture (writes filtered out?)")
    if foreign_host:
        invalid.append(f"procmon: {foreign_host} host-named record(s) on the sources from another process id than the session's")
    # a non-ASCII name may reach the CSV re-encoded: such names are matched on their ASCII skeleton
    missing_objs = sorted(r for r in expected_files if r not in seen_rel and not (not r.isascii() and skeleton(r) in seen_skel))
    if expected_files and missing_objs:
        invalid.append(f"procmon: {len(missing_objs)} of {len(expected_files)} source files never appear in the capture "
                       f"(incomplete or filtered), e.g. {missing_objs[0]}")
    return {"rows": rows, "app_processes_seen": sorted(seen), "app_pids": {k: len(v) for k, v in pids.items()},
            "start_sentinel_row": start_at, "end_sentinel_row": end_at, "host_operations_on_sources": host_ops,
            "worker_operations_on_sources": worker_ops, "worker_reads_on_sources": worker_reads,
            "app_operations_on_sources": ops, "controls_on_sources": controls, "offences": offences,
            "other_processes_on_sources": others, "malformed_rows": len(malformed), "aliased_paths": aliases[:20],
            "aliased_path_count": len(aliases), "paths_with_undecodable_bytes": undecodable,
            "source_files_seen": len(expected_files) - len(missing_objs), "source_files_expected": len(expected_files)}


def decide(base, csvfile, fb, fa, fus, fue, fman):
    invalid, fails = [], []
    man = load_json(fman, "manifest", invalid)
    rid, expected = check_manifest(man, base, invalid)
    before = load_json(fb, "digest before", invalid)
    after = load_json(fa, "digest after", invalid)
    us = load_json(fus, "journal start", invalid)
    ue = load_json(fue, "journal end", invalid)
    SRC_HOLDER[0] = norm(os.path.join(base, "Samples"))
    bo = check_digest(before, "digest before", rid, invalid)
    check_digest(after, "digest after", rid, invalid)
    if bo and expected and set(bo) != expected:
        invalid.append(f"digest before: the inventory differs from the manifest ({len(set(bo) ^ expected)} object(s))")
    distinct = {str(o.get("file_id")).split(":")[-1].lower() for o in bo.values() if isinstance(o, dict)} if bo else None
    offending = check_journal(us, ue, rid, distinct, invalid)
    files = sorted(norm(r).lstrip("\\") for r, o in (bo or {}).items() if isinstance(o, dict) and o.get("kind") == "file")
    pm = check_procmon(csvfile, base, rid, invalid, files)
    diffs, la_changed = compare_digests(before or {}, after or {})
    if offending:
        fails.append(f"change journal: {offending} record(s) on source objects")
    if pm and pm["offences"]:
        fails.append(f"access: {len(pm['offences'])} operation(s) outside the read-only allowlist")
    if diffs:
        fails.append(f"digests: {len(diffs)} difference(s)")
    verdict = "INVALID" if invalid else ("FAIL" if fails else "PASS")
    return {"verdict": verdict, "invalid": invalid, "fails": fails, "run_id": rid, "source_objects": len(expected),
            "journal": {k: (ue or {}).get(k) for k in ("journal_id", "start_usn", "end_usn", "records_read", "offending", "close_only")},
            "journal_records_touching_sources": (ue or {}).get("records_touching_sources", []),
            "procmon": pm, "digest_differences": diffs, "last_access_changed": la_changed}


def main():
    if len(sys.argv) < 9:
        print(__doc__); return 3
    base, csvfile, fb, fa, fus, fue, fman, out = sys.argv[1:9]
    envtxt = ""
    if len(sys.argv) > 9:
        with open(sys.argv[9], encoding="utf-8", errors="replace") as f:
            envtxt = f.read()
    os.makedirs(out, exist_ok=True)
    try:
        rep = decide(base, csvfile, fb, fa, fus, fue, fman)
    except Exception as e:                                       # G2C-10: never a crash read as FAIL or PASS
        rep = {"verdict": "INVALID", "invalid": [f"checker could not evaluate the evidence: {type(e).__name__}: {e}"], "fails": [],
               "run_id": None, "source_objects": 0, "journal": {}, "journal_records_touching_sources": [], "procmon": None,
               "digest_differences": [], "last_access_changed": []}
    rep["environment"] = envtxt
    rep["inputs_sha256"] = {os.path.basename(x): (sha256(x) if os.path.isfile(x) else None) for x in (csvfile, fb, fa, fus, fue, fman)}
    rep["checker_sha256"] = sha256(__file__)
    with open(os.path.join(out, "n19b-report.json"), "w", encoding="utf-8") as f:
        json.dump(rep, f, indent=1)
    pm = rep["procmon"] or {}
    lines = [f"N19 B verdict: {rep['verdict']}", f"run id: {rep['run_id']}", f"source objects (manifest): {rep['source_objects']}",
             f"journal: {rep['journal']}", f"procmon rows: {pm.get('rows')}; app processes: {pm.get('app_processes_seen')} pids {pm.get('app_pids')}",
             f"sentinels: start row {pm.get('start_sentinel_row')}, end row {pm.get('end_sentinel_row')}",
             f"host / worker operations on sources: {pm.get('host_operations_on_sources')} / {pm.get('worker_operations_on_sources')} (worker reads {pm.get('worker_reads_on_sources')})",
             f"app operations on sources: {pm.get('app_operations_on_sources')}",
             f"controls on sources: {pm.get('controls_on_sources')}",
             f"other processes on sources (diagnostic): {pm.get('other_processes_on_sources')}",
             f"LastAccess changed on {len(rep['last_access_changed'])} object(s) (reported, not a modification)"]
    lines += [f"INVALID: {x}" for x in rep["invalid"]] + [f"FAIL: {x}" for x in rep["fails"]]
    lines += ["  " + x for x in pm.get("offences", [])[:50]] + ["  " + x for x in rep["digest_differences"][:50]]
    with open(os.path.join(out, "n19b-report.txt"), "w", encoding="utf-8") as f:
        f.write("\n".join(lines) + "\n")
    print("\n".join(lines))
    return 0 if rep["verdict"] == "PASS" else (2 if rep["verdict"] == "INVALID" else 1)


if __name__ == "__main__":
    sys.exit(main())
