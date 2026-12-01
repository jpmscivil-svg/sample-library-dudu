#!/usr/bin/env python3
"""G1a file-write + socket monitor for one full library session (N01 §4, C-4).

Linux:   write_monitor.py linux  <base> <fullrun exe> <product exe> <out dir>
         runs `sld_fullrun --run` under strace -f -y and inspects every write-capable syscall of the whole process tree.
Windows: write_monitor.py procmon <base> <procmon csv> <out dir>
         inspects a Process Monitor capture (CSV) of sld_fullrun.exe + SampleLibraryDudu.exe.
Fails (exit 1) on any write attempt outside the data, assets or export roots, and on any network socket.
"""
import csv, json, os, re, subprocess, sys

ALLOWED_DIRS = ["AppData", "Assets", "Exports"]


def norm(p, win=False):
    p = os.path.normpath(p)
    return p.lower() if win else p


def under(path, roots, win=False):
    path = norm(path, win)
    for r in roots:
        r = norm(r, win)
        if path == r or path.startswith(r + ("\\" if win else "/")):
            return True
    return False


def linux(base, fullrun, product, out, extra=()):
    base = os.path.realpath(base)
    allowed = [os.path.join(base, d) for d in ALLOWED_DIRS]
    trace = os.path.join(out, "strace.txt")
    calls = "openat,open,creat,mkdir,mkdirat,rename,renameat,renameat2,unlink,unlinkat,rmdir,link,linkat,symlink,symlinkat,truncate,chmod,fchmodat,utimensat,socket,connect"
    cmd = ["strace", "-f", "-qq", "-y", "-s", "4096", "-e", "trace=" + calls, "-o", trace, fullrun, "--run", base, product, *extra]
    rc = subprocess.call(cmd)
    writes, outside, sockets = [], [], []
    rx = re.compile(r'^(\d+)\s+(\w+)\((.*)\)\s+=\s+(-?\d+|\?)')
    for line in open(trace, encoding="utf-8", errors="replace"):
        m = rx.match(line.strip())
        if not m:
            continue
        pid, call, args, res = m.groups()
        if call in ("socket", "connect"):
            fam = re.search(r'AF_\w+', args)
            fam = fam.group(0) if fam else "?"
            if fam not in ("AF_UNIX", "AF_LOCAL"):
                sockets.append(line.strip())
            continue
        strs = re.findall(r'"((?:[^"\\]|\\.)*)"', args)
        dirs = re.findall(r'^(-?\d+|AT_FDCWD)<([^>]*)>', args) or re.findall(r'(\d+)<([^>]*)>', args)
        def resolve(s):
            if s.startswith("/"):
                return s
            d = dirs[0][1] if dirs else os.getcwd()
            return os.path.join(d, s)
        targets = []
        if call in ("openat", "open", "creat"):
            if call == "creat" or re.search(r'O_WRONLY|O_RDWR|O_CREAT|O_TRUNC|O_APPEND', args):
                targets = [resolve(strs[0])] if strs else []
        elif call in ("rename", "renameat", "renameat2", "link", "linkat", "symlink", "symlinkat"):
            # destination is the last path; for *at forms the second dirfd decodes the destination dir
            fds = re.findall(r'(-?\d+|AT_FDCWD)<([^>]*)>', args)
            if strs:
                dst = strs[-1]
                if not dst.startswith("/") and len(fds) >= 2:
                    dst = os.path.join(fds[-1][1], dst)
                elif not dst.startswith("/"):
                    dst = resolve(dst)
                src = strs[0] if call.startswith("rename") else None
                targets = [dst] + ([resolve(src)] if src else [])
        elif strs:
            targets = [resolve(strs[0])]
        for t in targets:
            if t.startswith("/dev/") or t.startswith("/proc/"):
                continue
            writes.append((call, t, res))
            if not under(t, allowed):
                outside.append(f"{call} {t} = {res} (pid {pid})")
    report = {"exit_code": rc, "write_syscalls": len(writes), "outside_allowed_roots": outside, "network_sockets": sockets,
              "allowed_roots": allowed}
    return report


def procmon(base, csvfile, out):
    base = os.path.realpath(base)
    allowed = [os.path.join(base, d) for d in ALLOWED_DIRS]
    procs = {"sld_fullrun.exe", "samplelibrarydudu.exe"}
    write_ops = {"WriteFile", "SetRenameInformationFile", "SetDispositionInformationFile", "SetDispositionInformationEx",
                 "SetEndOfFileInformationFile", "SetAllocationInformationFile", "SetBasicInformationFile", "SetLinkInformationFile",
                 "SetSecurityFile"}
    # NTFS metadata files ($LogFile, $Mft, $Bitmap ...) are written by the file system itself (journal / MFT updates for
    # the process's own allowed writes); image-section mappings (CreateFileMapping) are DLL loads, not writes
    ntfs_meta = re.compile(r'^[a-zA-Z]:\\\$')
    writes, outside, sockets, seen = 0, [], [], set()
    with open(csvfile, encoding="utf-8-sig", errors="replace", newline="") as f:
        for row in csv.DictReader(f):
            name = (row.get("Process Name") or "").lower()
            if name not in procs:
                continue
            seen.add(name)
            op = row.get("Operation") or ""; path = row.get("Path") or ""; detail = row.get("Detail") or ""
            if op.startswith("TCP") or op.startswith("UDP"):
                sockets.append(f"{name} {op} {path}")
                continue
            is_write = op in write_ops
            if op == "CreateFile":
                acc = re.search(r'Desired Access: ([^,]*(?:, [^:]*)?)', detail)
                disp = re.search(r'Disposition: (\w+)', detail)
                acc = acc.group(1) if acc else ""
                disp = disp.group(1) if disp else ""
                is_write = bool(re.search(r'Write|Delete|Generic All|Append', acc)) or disp in ("Create", "Supersede", "Overwrite", "OverwriteIf")
            if not is_write or not path or path.startswith("\\\\.\\") or path.upper().startswith("\\DEVICE\\") or path.startswith("HK"):
                continue
            if ntfs_meta.match(path):
                continue
            writes += 1
            if not under(path, allowed, win=True):
                outside.append(f"{name} {op} {path} [{row.get('Result')}]")
    return {"processes_seen": sorted(seen), "write_operations": writes, "outside_allowed_roots": outside,
            "network_sockets": sockets, "allowed_roots": allowed}


def main():
    mode = sys.argv[1]
    if mode == "linux":
        base, fullrun, product, out = sys.argv[2:6]
        os.makedirs(out, exist_ok=True)
        rep = linux(base, fullrun, product, out, sys.argv[6:])
        ok = rep["exit_code"] == 0 and not rep["outside_allowed_roots"] and not rep["network_sockets"] and rep["write_syscalls"] > 0
    else:
        _, _, base, csvfile, out = sys.argv
        os.makedirs(out, exist_ok=True)
        rep = procmon(base, csvfile, out)
        ok = not rep["outside_allowed_roots"] and not rep["network_sockets"] and rep["write_operations"] > 0 and len(rep["processes_seen"]) == 2
    rep["pass"] = ok
    # aggregate repeated entries so the log shows every distinct offender
    for key in ("outside_allowed_roots", "network_sockets"):
        agg = {}
        for e in rep[key]:
            agg[e] = agg.get(e, 0) + 1
        rep[key] = [f"{k}  x{v}" if v > 1 else k for k, v in agg.items()]
    with open(os.path.join(out, f"write-monitor-{mode}.json"), "w") as f:
        json.dump(rep, f, indent=1)
    print(json.dumps({k: (v if not isinstance(v, list) or len(v) < 200 else v[:200] + ["..."]) for k, v in rep.items()}, indent=1))
    sys.exit(0 if ok else 1)


if __name__ == "__main__":
    main()
