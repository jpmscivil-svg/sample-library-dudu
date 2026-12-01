#!/usr/bin/env python3
"""Self-test of write_monitor.py's parsers (N09 SLD-G1a-014). Runs on Linux and Windows CI.

Every case is a synthetic trace line / Process Monitor row with a known verdict: allowed writes, disallowed creates,
renames (source and destination side), *at calls through directory descriptors, shared writable mappings, fd-only
operations, aliases through real links/junctions, unresolvable descriptor re-opens, split (unfinished/resumed)
lines, network sockets, and the narrowly-scoped Linux platform exception.
"""
import csv, os, shutil, subprocess, sys, tempfile

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import write_monitor as wm

failures = []


def check(name, cond):
    print(("PASS " if cond else "FAIL ") + name)
    if not cond:
        failures.append(name)


def linux_cases():
    base = os.path.realpath(tempfile.mkdtemp())
    for d in ("AppData", "Assets", "Exports", "Samples"):
        os.makedirs(os.path.join(base, d))
    allowed = [os.path.join(base, d) for d in wm.ALLOWED_DIRS]
    S, E, A = (os.path.join(base, d) for d in ("Samples", "Exports", "AppData"))
    alias = os.path.join(E, "alias")
    os.symlink(S, alias)                                  # an "allowed" path that really lands in the source

    def run(lines, image="/opt/product"):
        d = tempfile.mkdtemp()
        with open(os.path.join(d, "t.100"), "w") as f:
            f.write("\n".join(lines) + "\n")
        r = wm.parse_strace_dir([os.path.join(d, "t.100")], allowed, "/", image)
        shutil.rmtree(d)
        return r

    def verdict(line, image="/opt/product"):
        r = run([line], image)
        return len(r["outside_allowed_roots"]), len(r["network_sockets"]), r["write_syscalls"], len(r["platform_exceptions"])

    cases = [
        ("allowed create",            f'openat(AT_FDCWD</>, "{A}/x.db", O_RDWR|O_CREAT, 0644) = 3<{A}/x.db>', (0, 0, 1, 0)),
        ("source create",             f'openat(AT_FDCWD</>, "{S}/x", O_WRONLY|O_CREAT, 0644) = 3', (1, 0, 1, 0)),
        ("source read is not a write", f'openat(AT_FDCWD</>, "{S}/x", O_RDONLY) = 3', (0, 0, 0, 0)),
        ("relative via dirfd",        f'openat(7<{S}>, "y.wav", O_WRONLY|O_CREAT|O_EXCL, 0600) = -1 EEXIST', (1, 0, 1, 0)),
        ("O_TMPFILE in source",       f'openat(AT_FDCWD</>, "{S}", O_RDWR|O_TMPFILE, 0600) = 4', (1, 0, 1, 0)),
        ("renameat2 into source",     f'renameat2(5<{E}>, "a.tmp", 6<{S}>, "a.wav", RENAME_NOREPLACE) = 0', (1, 0, 2, 0)),
        ("rename out of source",      f'rename("{S}/a.wav", "{E}/a.wav") = 0', (1, 0, 2, 0)),
        ("rename within allowed",     f'renameat2(5<{E}>, "a.tmp", 5<{E}>, "a.wav", RENAME_NOREPLACE) = 0', (0, 0, 2, 0)),
        ("linkat into source",        f'linkat(5<{E}>, "a", 6<{S}>, "b", 0) = 0', (1, 0, 1, 0)),
        ("symlinkat target is data",  f'symlinkat("{S}/z", 5<{E}>, "lnk") = 0', (0, 0, 1, 0)),
        ("unlinkat in source",        f'unlinkat(6<{S}>, "a.wav", 0) = 0', (1, 0, 1, 0)),
        ("mkdirat in source",         f'mkdirat(6<{S}>, "new", 0700) = 0', (1, 0, 1, 0)),
        ("ftruncate source fd",       f'ftruncate(9<{S}/a.wav>, 0) = 0', (1, 0, 1, 0)),
        ("fchmod source fd",          f'fchmod(9<{S}/a.wav>, 0777) = 0', (1, 0, 1, 0)),
        ("utimensat fd only",         f'utimensat(9<{S}/a.wav>, NULL, NULL, 0) = 0', (1, 0, 1, 0)),
        ("shared writable mmap",      f'mmap(NULL, 4096, PROT_READ|PROT_WRITE, MAP_SHARED, 9<{S}/a.wav>, 0) = 0x7f0000000000', (1, 0, 1, 0)),
        ("private writable mmap",     f'mmap(NULL, 4096, PROT_READ|PROT_WRITE, MAP_PRIVATE, 9<{S}/a.wav>, 0) = 0x7f0000000000', (0, 0, 0, 0)),
        ("shared read-only mmap",     f'mmap(NULL, 4096, PROT_READ, MAP_SHARED, 9<{S}/a.wav>, 0) = 0x7f0000000000', (0, 0, 0, 0)),
        ("alias through symlink",     f'openat(AT_FDCWD</>, "{alias}/planted.txt", O_WRONLY|O_CREAT, 0644) = 3', (1, 0, 1, 0)),
        ("descriptor re-open",        'openat(AT_FDCWD</>, "/proc/self/fd/9", O_RDWR) = 10', (1, 0, 1, 0)),
        ("/dev/null exempt",          'openat(AT_FDCWD</>, "/dev/null", O_WRONLY) = 3</dev/null>', (0, 0, 0, 0)),
        ("inet socket",               'socket(AF_INET, SOCK_STREAM, IPPROTO_TCP) = 5', (0, 1, 0, 0)),
        ("inet6 connect",             'connect(5<socket:[1]>, {sa_family=AF_INET6, sin6_port=htons(443)}, 28) = -1 ENETUNREACH', (0, 1, 0, 0)),
        ("unix socket ok",            'socket(AF_UNIX, SOCK_STREAM|SOCK_CLOEXEC, 0) = 5', (0, 0, 0, 0)),
    ]
    for name, line, want in cases:
        got = verdict(line)
        check(f"linux: {name} -> {got}", got == want)

    check("linux: tail sentinel seen", run([f'openat(AT_FDCWD</>, "{A}/{wm.TAIL_SENTINEL}", O_WRONLY|O_CREAT|O_TRUNC, 0666) = 3'])["tail_sentinel_seen"] is True)
    check("linux: no tail sentinel", run([f'openat(AT_FDCWD</>, "{A}/x", O_WRONLY|O_CREAT, 0666) = 3'])["tail_sentinel_seen"] is False)
    # split call (unfinished / resumed) is joined and judged
    r = run([f'openat(AT_FDCWD</>, "{S}/split", O_WRONLY|O_CREAT <unfinished ...>', '<... openat resumed>, 0644) = 3'])
    check("linux: unfinished/resumed joined", len(r["outside_allowed_roots"]) == 1)

    # platform exception: only the gsettings image, only its cache; the product writing there is still an offence
    cache = os.path.join(os.path.expanduser("~"), ".cache", "dconf", "user")
    check("linux: gsettings cache write is a listed exception",
          verdict(f'openat(AT_FDCWD</>, "{cache}", O_RDWR|O_CREAT, 0644) = 6', "/usr/bin/gsettings") == (0, 0, 1, 1))
    check("linux: product writing the same cache is an offence",
          verdict(f'openat(AT_FDCWD</>, "{cache}", O_RDWR|O_CREAT, 0644) = 6')[0] == 1)
    check("linux: gsettings writing the source is an offence",
          verdict(f'openat(AT_FDCWD</>, "{S}/x", O_WRONLY|O_CREAT, 0644) = 6', "/usr/bin/gsettings")[0] == 1)

    # process tree: a thread/child created by clone inherits the image of its creator; execve replaces it
    d = tempfile.mkdtemp()
    with open(os.path.join(d, "t.1"), "w") as f:
        f.write('execve("/opt/product", ["/opt/product", "--selftest"], 0x0 /* 3 vars */) = 0\nclone3({flags=CLONE_VM}, 88) = 2\nclone(child_stack=NULL, flags=SIGCHLD) = 3\n')
    with open(os.path.join(d, "t.2"), "w") as f:
        f.write(f'openat(AT_FDCWD</>, "{cache}", O_RDWR|O_CREAT, 0644) = 6\n')
    with open(os.path.join(d, "t.3"), "w") as f:
        f.write('execve("/usr/bin/gsettings", ["/usr/bin/gsettings", "get"], 0x0 /* 3 vars */) = 0\n' + f'openat(AT_FDCWD</>, "{cache}", O_RDWR|O_CREAT, 0644) = 6\n')
    r = wm.parse_strace_dir([os.path.join(d, f) for f in os.listdir(d)], allowed, "/", "?")
    check("linux: thread of the product is attributed to the product", len(r["outside_allowed_roots"]) == 1 and "(pid 2, /opt/product)" in r["outside_allowed_roots"][0])
    check("linux: exec'd gsettings child is attributed to gsettings", len(r["platform_exceptions"]) == 1)
    shutil.rmtree(d)
    shutil.rmtree(base)


def windows_cases():
    base = os.path.realpath(tempfile.mkdtemp()) if os.name == "nt" else "C:\\t\\base"
    S, E = base + "\\Samples", base + "\\Exports"
    allowed = [wm.resolve_alias(base + "\\" + d, win=True) for d in wm.ALLOWED_DIRS]
    junction = None
    if os.name == "nt":
        for d in ("AppData", "Assets", "Exports", "Samples"):
            os.makedirs(os.path.join(base, d))
        junction = E + "\\junc"
        subprocess.check_call(["cmd", "/c", "mklink", "/J", junction, S], stdout=subprocess.DEVNULL)

    def rows(*rs):
        d = tempfile.mkdtemp()
        p = os.path.join(d, "c.csv")
        with open(p, "w", newline="", encoding="utf-8") as f:
            w = csv.writer(f)
            w.writerow(["Time of Day", "Process Name", "PID", "Operation", "Path", "Result", "Detail"])
            for r in rs:
                w.writerow(["0", r[0], r[1], r[2], r[3], "SUCCESS", r[4]])
        rep = wm.parse_procmon(p, allowed)
        shutil.rmtree(d)
        return rep

    P = "SampleLibraryDudu.exe"
    cases = [
        ("allowed create", (P, 1, "CreateFile", base + "\\AppData\\x.db", "Desired Access: Generic Read/Write, Disposition: Create, Options: ,"), 0),
        ("source create", (P, 1, "CreateFile", S + "\\x.wav", "Desired Access: Generic Write, Disposition: Create, Options: ,"), 1),
        ("source read", (P, 1, "CreateFile", S + "\\x.wav", "Desired Access: Generic Read, Disposition: Open, Options: ,"), 0),
        ("OpenIf read-only can create", (P, 1, "CreateFile", S + "\\new.txt", "Desired Access: Read Attributes, Disposition: OpenIf, Options: ,"), 1),
        ("OverwriteIf", (P, 1, "CreateFile", S + "\\x.wav", "Desired Access: Read Data, Disposition: OverwriteIf, Options: ,"), 1),
        ("delete access", (P, 1, "CreateFile", S + "\\x.wav", "Desired Access: Delete, Disposition: Open, Options: ,"), 1),
        ("rename dest in source", (P, 1, "SetRenameInformationFile", E + "\\a.tmp", "ReplaceIfExists: False, FileName: " + S + "\\a.wav"), 1),
        ("rename within allowed", (P, 1, "SetRenameInformationFile", E + "\\a.tmp", "ReplaceIfExists: False, FileName: " + E + "\\a.wav"), 0),
        ("rename without destination", (P, 1, "SetRenameInformationFile", E + "\\a.tmp", "ReplaceIfExists: False"), 1),
        ("hard link dest in source", (P, 1, "SetLinkInformationFile", E + "\\a", "ReplaceIfExists: False, FileName: " + S + "\\b"), 1),
        ("delete in source", (P, 1, "SetDispositionInformationEx", S + "\\a.wav", "Flags: FILE_DISPOSITION_DELETE"), 1),
        ("writable section", (P, 1, "CreateFileMapping", S + "\\a.wav", "SyncType: SyncTypeOther, PageProtection: PAGE_READWRITE"), 1),
        ("image section", (P, 1, "CreateFileMapping", "C:\\Windows\\System32\\x.dll", "SyncType: SyncTypeCreateSection, PageProtection: PAGE_EXECUTE|SEC_IMAGE"), 0),
        ("other process ignored", ("explorer.exe", 9, "CreateFile", S + "\\x.wav", "Desired Access: Generic Write, Disposition: Create"), 0),
        ("ntfs metadata", (P, 1, "WriteFile", "C:\\$LogFile", "Offset: 0"), 0),
    ]
    if junction:
        cases.append(("junction alias", (P, 1, "CreateFile", junction + "\\planted.txt", "Desired Access: Generic Write, Disposition: Create, Options: ,"), 1))
    for name, row, want in cases:
        got = len(rows(row)["outside_allowed_roots"])
        check(f"procmon: {name} -> {got}", got == want)
    r = rows((P, 1, "TCP Connect", "host:443", ""))
    check("procmon: TCP is a network offence", len(r["network_sockets"]) == 1)
    r = rows((P, 1, "CreateFile", base + "\\AppData\\a", "Disposition: Create"), (P, 2, "CreateFile", base + "\\AppData\\b", "Disposition: Create"),
             ("sld_fullrun.exe", 3, "CreateFile", base + "\\Exports\\c", "Disposition: Create"))
    check("procmon: process tree counted", r["process_count"].get("samplelibrarydudu.exe") == 2 and len(r["processes_seen"]) == 2)
    check("procmon: no tail sentinel -> capture incomplete", r["tail_sentinel_seen"] is False)
    r = rows(("sld_fullrun.exe", 3, "CreateFile", base + "\\AppData\\" + wm.TAIL_SENTINEL, "Desired Access: Generic Write, Disposition: OverwriteIf"))
    check("procmon: tail sentinel seen", r["tail_sentinel_seen"] is True and not r["outside_allowed_roots"])
    if os.name == "nt":
        subprocess.call(["cmd", "/c", "rmdir", junction])
        shutil.rmtree(base)


if os.name != "nt":
    linux_cases()
windows_cases()
print(f"{'OK' if not failures else 'FAILED'}: {len(failures)} failure(s)")
sys.exit(1 if failures else 0)
