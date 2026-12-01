#!/usr/bin/env python3
"""G1a file-write + socket monitor (N01 §4, C-4; corrected for N09 SLD-G1a-014).

What is monitored, in one capture each:
  1. the PRODUCT's own bootstrap: `SampleLibraryDudu --selftest <AppData> <Samples>` (GUI initialisation, AppModel open,
     protected-root bootstrap, stores, worker spawn, screenshot + backup through SafeWriter);
  2. a full library session: `sld_fullrun --run` (roots, stores + migrations + backup, scan of every file through the
     worker processes, render, asset, every export format incl. FX preset and MIDI map).
Every process of both trees is traced (workers included).

Linux:   write_monitor.py linux   <base> <fullrun exe> <product exe> <out dir> [--negative-control]
         strace -ff (one raw file per process, no interleaving), -y (fds decoded to kernel paths).
Windows: write_monitor.py procmon <base> <procmon csv> <out dir>
         inspects a Process Monitor capture (CSV) of the same two runs.
Self-test of the parsers: tools/test_write_monitor.py (run in CI).

A write-capable operation is any create/open-for-write/truncate/rename (source AND destination)/link/unlink/mkdir/
rmdir/chmod/chown/utime/xattr/fallocate/shared writable mmap, successful or not. The check fails on any such operation
whose target, after alias resolution (realpath of the deepest existing ancestor), is outside the data, assets and
export roots, and on any socket that is not a local (AF_UNIX) socket. Targets that cannot be resolved (e.g.
/proc/<pid>/fd/N re-opens) fail closed.
"""
import csv, glob, hashlib, json, os, re, subprocess, sys, tarfile

ALLOWED_DIRS = ["AppData", "Assets", "Exports"]
LINUX_CALLS = ("open,openat,openat2,creat,open_by_handle_at,mkdir,mkdirat,mknod,mknodat,rename,renameat,renameat2,"
               "unlink,unlinkat,rmdir,link,linkat,symlink,symlinkat,truncate,ftruncate,fallocate,chmod,fchmod,fchmodat,"
               "chown,fchown,lchown,fchownat,utime,utimes,utimensat,futimesat,setxattr,lsetxattr,fsetxattr,removexattr,"
               "lremovexattr,fremovexattr,mmap,socket,connect,bind,sendto,sendmsg,execve,clone,clone3,fork,vfork")
# Linux CI only (the product ships for Windows): JUCE's X11 back end asks the desktop for its theme/scale by running
# /usr/bin/gsettings, and gsettings (a system tool, not product code) refreshes the user's dconf cache. Writes are
# exempt ONLY when the writing process image is that tool AND the target is that cache; they are listed in the report.
TAIL_SENTINEL = "zz-monitor-tail-sentinel.txt"   # written by sld_fullrun as its very last act
PLATFORM_EXCEPTIONS = [("/usr/bin/gsettings", os.path.join(os.path.expanduser("~"), ".cache"))]
FD_CALLS = {"ftruncate", "fallocate", "fchmod", "fchown", "fsetxattr", "fremovexattr"}
PATH_FIRST = {"mkdir", "mknod", "unlink", "rmdir", "truncate", "chmod", "chown", "lchown", "utime", "utimes",
              "setxattr", "lsetxattr", "removexattr", "lremovexattr"}
AT_CALLS = {"mkdirat", "mknodat", "unlinkat", "fchmodat", "fchownat", "utimensat", "futimesat"}
TWO_PATH = {"rename", "renameat", "renameat2", "link", "linkat", "symlink", "symlinkat"}


def sha256(path):
    h = hashlib.sha256()
    with open(path, "rb") as f:
        for b in iter(lambda: f.read(1 << 20), b""):
            h.update(b)
    return h.hexdigest()


def resolve_alias(p, win=False):
    """realpath of the deepest existing ancestor + the remaining components (the target may no longer exist)."""
    p = os.path.normpath(p)
    rest = []
    cur = p
    while cur and not os.path.lexists(cur):
        parent, leaf = os.path.split(cur)
        if parent == cur:
            break
        rest.insert(0, leaf)
        cur = parent
    base = os.path.realpath(cur) if cur else cur
    out = os.path.join(base, *rest) if rest else base
    out = os.path.normpath(out)
    return out.lower() if win else out


def under(path, roots, win=False):
    sep = "\\" if win else "/"
    for r in roots:
        if path == r or path.startswith(r.rstrip(sep) + sep):
            return True
    return False


# ------------------------------------------------------------------------------------------------------------ Linux
STR = r'"((?:[^"\\]|\\.)*)"'
FDP = r'(-?\d+|AT_FDCWD)<([^>]*)>'
LINE = re.compile(r'^(?:\[pid\s+\d+\]\s+)?(\w+)\((.*)\)\s+=\s+(-?\d+|\?|0x[0-9a-f]+)')


def unescape(s):
    return bytes(s, "utf-8").decode("unicode_escape").encode("latin-1").decode("utf-8", "replace")


def join_resumed(lines):
    """strace may split a call into '<unfinished ...>' + '<... name resumed>'; join them (defensive with -ff)."""
    pending, out = None, []
    for ln in lines:
        ln = ln.rstrip("\n")
        if ln.endswith("<unfinished ...>"):
            pending = ln[: -len("<unfinished ...>")].rstrip()
            continue
        m = re.match(r'^(?:\[pid\s+\d+\]\s+)?<\.\.\. \w+ resumed>\s*(.*)$', ln)
        if m and pending is not None:
            ln = pending + m.group(1)
            pending = None
        out.append(ln)
    return out


def analyse_linux_call(call, args, cwd):
    """returns (targets, socket_offence) for one decoded syscall; targets are raw (unresolved) paths, None = unresolvable"""
    strs = [unescape(s) for s in re.findall(STR, args)]
    fds = re.findall(FDP, args)

    def at(dirfd_path, s):
        if s.startswith("/"):
            return s
        return os.path.join(dirfd_path if dirfd_path is not None else cwd, s)

    if call in ("socket", "connect", "bind", "sendto", "sendmsg"):
        fam = re.search(r'AF_\w+', args)
        if call == "socket" or fam:
            fam = fam.group(0) if fam else "?"
            if fam not in ("AF_UNIX", "AF_LOCAL"):
                return [], f"{call}({fam})"
        return [], None
    if call == "mmap":
        # writable SHARED mapping of a file descriptor writes the file; private/anonymous mappings do not
        if "PROT_WRITE" in args and "MAP_SHARED" in args:
            m = re.search(r',\s*(\d+)<([^>]*)>,', args)
            if m:
                return [m.group(2)], None
        return [], None
    if call in ("open", "creat"):
        if call == "creat" or re.search(r'O_WRONLY|O_RDWR|O_CREAT|O_TRUNC|O_APPEND|O_TMPFILE', args):
            return [at(None, strs[0])] if strs else [None], None
        return [], None
    if call in ("openat", "openat2"):
        if re.search(r'O_WRONLY|O_RDWR|O_CREAT|O_TRUNC|O_APPEND|O_TMPFILE', args):
            d = fds[0][1] if fds else None
            return [at(d, strs[0])] if strs else [None], None
        return [], None
    if call == "open_by_handle_at":
        if re.search(r'O_WRONLY|O_RDWR|O_TRUNC|O_APPEND', args):
            return [None], None
        return [], None
    if call in FD_CALLS:
        m = re.match(r'\s*(\d+)<([^>]*)>', args)
        return ([m.group(2)] if m else [None]), None
    if call in PATH_FIRST:
        return ([at(None, strs[0])] if strs else [None]), None
    if call in AT_CALLS:
        d = fds[0][1] if fds else None
        if call == "utimensat" and not strs:      # utimensat(fd, NULL, ...) acts on the fd itself
            return ([d] if d else [None]), None
        return ([at(d, strs[0])] if strs else [None]), None
    if call in TWO_PATH:
        if len(strs) < 2:
            return [None], None
        if call in ("rename", "link", "symlink"):
            src, dst = at(None, strs[0]), at(None, strs[1])
        elif call == "symlinkat":                  # symlinkat(target, newdirfd, linkpath): target is only data
            src, dst = None, at(fds[0][1] if fds else None, strs[1])
        else:                                      # renameat/renameat2/linkat(olddirfd, old, newdirfd, new)
            od = fds[0][1] if len(fds) >= 1 else None
            nd = fds[1][1] if len(fds) >= 2 else od
            src, dst = at(od, strs[0]), at(nd, strs[1])
        if call.startswith("rename"):
            return [dst, src], None
        return [dst], None
    return [], None


def is_exempt(p):
    if p is None:
        return False
    if re.match(r'^/proc/(self|thread-self|\d+)/fd/', p):
        return False                               # re-open through a descriptor link: resolved separately (fails closed)
    return p.startswith("/dev/") or p.startswith("/proc/") or p.startswith("/sys/")


def parse_strace_dir(files, allowed, cwd, root_image="?"):
    writes, outside, sockets, excepted, sentinel = 0, [], [], [], False
    parsed, image, parent, execs = {}, {}, {}, []
    for path in sorted(files):
        pid = path.rsplit(".", 1)[-1]
        with open(path, encoding="utf-8", errors="replace") as f:
            parsed[pid] = join_resumed(f.readlines())
    # process tree: images from execve, threads/children inherit from the clone/fork that created them
    for pid, lines in parsed.items():
        for ln in lines:
            m = LINE.match(ln.strip())
            if not m:
                continue
            call, args, res = m.groups()
            if call == "execve" and res == "0":
                strs = [unescape(x) for x in re.findall(STR, args)]
                if strs:
                    image[pid] = strs[0]
                    execs.append({"pid": pid, "argv": strs[1:4]})
            elif call in ("clone", "clone3", "fork", "vfork") and res.isdigit():
                parent.setdefault(res, pid)

    def image_of(pid, depth=0):
        if pid in image:
            return image[pid]
        if pid in parent and depth < 64:
            return image_of(parent[pid], depth + 1)
        return root_image

    for pid, lines in parsed.items():
        img = image_of(pid)
        for ln in lines:
            m = LINE.match(ln.strip())
            if not m:
                continue
            call, args, res = m.groups()
            targets, sock = analyse_linux_call(call, args, cwd)
            if sock:
                sockets.append(f"{sock} = {res} (pid {pid}, {img})")
                continue
            for t in targets:
                if is_exempt(t):
                    continue
                writes += 1
                if t is not None and os.path.basename(t) == TAIL_SENTINEL:
                    sentinel = True
                if t is None or re.match(r'^/proc/', t):
                    outside.append(f"{call} <unresolvable> = {res} (pid {pid}, {img})")
                    continue
                rt = resolve_alias(t)
                if under(rt, allowed):
                    continue
                entry = f"{call} {t}" + (f" -> {rt}" if rt != os.path.normpath(t) else "") + f" = {res} (pid {pid}, {img})"
                if any(img == exe and under(rt, [os.path.realpath(d)]) for exe, d in PLATFORM_EXCEPTIONS):
                    excepted.append(entry)
                else:
                    outside.append(entry)
    return {"threads_traced": len(parsed), "processes_executed": execs, "write_syscalls": writes, "tail_sentinel_seen": sentinel,
            "outside_allowed_roots": outside, "network_sockets": sockets, "platform_exceptions": excepted}


def traced(cmd, tracedir, label, env=None):
    os.makedirs(tracedir, exist_ok=True)
    prefix = os.path.join(tracedir, label)
    full = ["strace", "-ff", "-qq", "-y", "-s", "4096", "-e", "trace=" + LINUX_CALLS, "-o", prefix, *cmd]
    rc = subprocess.call(full, env=env)
    return rc, glob.glob(prefix + ".*")


def linux(base, fullrun, product, out, extra=()):
    base = os.path.realpath(base)
    allowed = [os.path.realpath(os.path.join(base, d)) for d in ALLOWED_DIRS]
    tracedir = os.path.join(out, "raw-strace")
    runs = {}
    # 1. product bootstrap (GUI process + its worker processes)
    rc, files = traced([product, "--selftest", os.path.join(base, "AppData"), os.path.join(base, "Samples")], tracedir, "selftest")
    runs["product_selftest"] = dict(exit_code=rc, **parse_strace_dir(files, allowed, os.getcwd(), product))
    # 2. full session
    rc, files = traced([fullrun, "--run", base, product, *extra], tracedir, "fullrun")
    runs["full_session"] = dict(exit_code=rc, **parse_strace_dir(files, allowed, os.getcwd(), fullrun))
    with tarfile.open(os.path.join(out, "raw-strace.tar.gz"), "w:gz") as tf:
        tf.add(tracedir, arcname="raw-strace")
    archive_sha = sha256(os.path.join(out, "raw-strace.tar.gz"))
    subprocess.call(["rm", "-rf", tracedir])
    return {"allowed_roots": allowed, "runs": runs,
            "digests": {"write_monitor.py": sha256(__file__), "sld_fullrun": sha256(fullrun), "SampleLibraryDudu": sha256(product),
                        "raw-strace.tar.gz": archive_sha}}


# ---------------------------------------------------------------------------------------------------------- Windows
WRITE_OPS = {"WriteFile", "SetRenameInformationFile", "SetRenameInformationEx", "SetDispositionInformationFile",
             "SetDispositionInformationEx", "SetEndOfFileInformationFile", "SetAllocationInformationFile",
             "SetBasicInformationFile", "SetLinkInformationFile", "SetLinkInformationEx", "SetSecurityFile",
             "SetEAFile", "SetValidDataLengthInformationFile", "SetShortNameInformationFile", "CreateFileMapping"}
WRITE_DISPOSITIONS = {"Create", "Supersede", "Overwrite", "OverwriteIf", "OpenIf"}   # OpenIf creates when absent
NTFS_META = re.compile(r'^[a-zA-Z]:\\\$')


def procmon_row_targets(op, path, detail):
    """returns the list of write targets of one Process Monitor row (empty if the row is not write-capable)"""
    if op == "CreateFile":
        acc = re.search(r'Desired Access: (.*?)(?:, Disposition:|$)', detail)
        disp = re.search(r'Disposition: (\w+)', detail)
        acc = acc.group(1) if acc else ""
        disp = disp.group(1) if disp else ""
        if re.search(r'Write|Delete|Generic All|Append|Write DAC|Write Owner', acc) or disp in WRITE_DISPOSITIONS:
            return [path]
        return []
    if op == "CreateFileMapping":
        # image (DLL) and read-only section mappings are not writes
        if re.search(r'PageProtection: [^,]*(READWRITE|WRITECOPY)', detail) and "SEC_IMAGE" not in detail:
            return [path]
        return []
    if op in WRITE_OPS:
        t = [path]
        if op.startswith("SetRenameInformation") or op.startswith("SetLinkInformation"):
            m = re.search(r'FileName: (.*?)(?:, \w+:|$)', detail)
            t.insert(0, m.group(1).strip() if m else None)     # destination; missing detail fails closed
        return t
    return []


def parse_procmon(csvfile, allowed, procs=("sld_fullrun.exe", "samplelibrarydudu.exe")):
    procs = set(procs)
    writes, outside, sockets, seen, pids, sentinel = 0, [], [], set(), {}, False
    with open(csvfile, encoding="utf-8-sig", errors="replace", newline="") as f:
        for row in csv.DictReader(f):
            name = (row.get("Process Name") or "").lower()
            if name not in procs:
                continue
            seen.add(name)
            pids.setdefault(name, set()).add(row.get("PID") or "?")
            op = row.get("Operation") or ""; path = row.get("Path") or ""; detail = row.get("Detail") or ""
            if op.startswith("TCP") or op.startswith("UDP"):
                sockets.append(f"{name} {op} {path}")
                continue
            for t in procmon_row_targets(op, path, detail):
                if t is not None and (not t or t.startswith("\\\\.\\") or t.upper().startswith("\\DEVICE\\") or t.startswith("HK")
                                      or t.upper() in ("CONIN$", "CONOUT$") or NTFS_META.match(t)):
                    continue
                writes += 1
                if t is not None and t.lower().endswith("\\" + TAIL_SENTINEL):
                    sentinel = True
                if t is None:
                    outside.append(f"{name} {op} {path} <destination unknown> [{row.get('Result')}]")
                    continue
                rt = resolve_alias(t, win=True)
                if not under(rt, allowed, win=True):
                    outside.append(f"{name} {op} {t} [{row.get('Result')}]")
    return {"processes_seen": sorted(seen), "process_count": {k: len(v) for k, v in pids.items()}, "write_operations": writes,
            "tail_sentinel_seen": sentinel,
            "outside_allowed_roots": outside, "network_sockets": sockets}


def procmon(base, csvfile, out):
    base = os.path.realpath(base)
    allowed = [resolve_alias(os.path.join(base, d), win=True) for d in ALLOWED_DIRS]
    rep = parse_procmon(csvfile, allowed)
    rep["allowed_roots"] = allowed
    rep["digests"] = {"write_monitor.py": sha256(__file__), "capture.csv": sha256(csvfile)}
    return rep


def aggregate(lst):
    agg = {}
    for e in lst:
        agg[e] = agg.get(e, 0) + 1
    return [f"{k}  x{v}" if v > 1 else k for k, v in agg.items()]


def main():
    mode = sys.argv[1]
    if mode == "linux":
        base, fullrun, product, out = sys.argv[2:6]
        os.makedirs(out, exist_ok=True)
        rep = linux(base, fullrun, product, out, sys.argv[6:])
        ok = True
        for r in rep["runs"].values():
            r["outside_allowed_roots"] = aggregate(r["outside_allowed_roots"])
            r["network_sockets"] = aggregate(r["network_sockets"])
            r["platform_exceptions"] = aggregate(r["platform_exceptions"])
            workers = sum(1 for e in r["processes_executed"] if "--worker" in e["argv"])
            r["worker_processes_traced"] = workers
            ok = ok and r["exit_code"] == 0 and not r["outside_allowed_roots"] and not r["network_sockets"] and r["write_syscalls"] > 0 and workers >= 1
        ok = ok and rep["runs"]["full_session"]["tail_sentinel_seen"]     # the capture covered the whole session
    else:
        _, _, base, csvfile, out = sys.argv
        os.makedirs(out, exist_ok=True)
        rep = procmon(base, csvfile, out)
        rep["outside_allowed_roots"] = aggregate(rep["outside_allowed_roots"])
        rep["network_sockets"] = aggregate(rep["network_sockets"])
        ok = (not rep["outside_allowed_roots"] and not rep["network_sockets"] and rep["write_operations"] > 0
              and len(rep["processes_seen"]) == 2 and rep["process_count"].get("samplelibrarydudu.exe", 0) >= 2
              and rep["tail_sentinel_seen"])
    rep["pass"] = ok
    with open(os.path.join(out, f"write-monitor-{mode}.json"), "w") as f:
        json.dump(rep, f, indent=1)
    print(json.dumps(rep, indent=1)[:200000])
    sys.exit(0 if ok else 1)


if __name__ == "__main__":
    main()
