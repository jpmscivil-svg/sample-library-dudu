#!/usr/bin/env python3
"""WO-L-D15 trials T1-T4: writes one mutant of library/app/AppModel.cpp IN PLACE (for a throwaway branch / work tree only;
never committed). Each mutant removes one property the order requires; the registered check named below must FAIL on it
while the same check PASSES on the unmutated candidate in the same job (VP-1 v1.3 paired control).

  T1  migrations before the data-folder lock      -> D15.C1 (C1-order) fails
  T2  data-folder lock released right after bootstrap -> D15.C7a fails (the probe acquires the lock)
  T3  lock artefact counted by the N17 emptiness rule  -> D15.C5exec fails (a first start is refused as non-empty)
  T4  existing-store path never acquires the data-folder lock -> D15.C7b fails (the probe acquires it)

Exit 0 when the mutation was applied exactly once; 2 if the anchor text was not found (the trial is then not executed).
"""
import sys

MUTANTS = {
    # T1: the user-data store is created and migrated BEFORE the data-folder lock (the D15 defect). Nothing is logged by
    # the mutant itself: Db::open's own write log records the early write.
    "T1": [("""    const auto pin = writer_->lockDirectory ("data", "");   // the registered data folder: the path still leads to it after""",
            """    {   // MUTANT T1
        std::error_code me;
        if (! fsys::exists (p8 (dataDir_) / "userdata.sqlite", me))
        {
            if (auto r = ud_.open (reg_, "data"); ! r.ok) { error = "user data: " + r.message; return false; }
            ud_.db().close();
        }
    }
    const auto pin = writer_->lockDirectory ("data", "");   // the registered data folder: the path still leads to it after""")],
    # T2: the data-folder lock is released right after the bootstrap
    "T2": [("""    if (! readOnly.empty()) startNote_ = "Your library is open READ ONLY for this session: " + readOnly + ". Everything saved before is intact; free some disk space and restart to make changes.";
    return true;""",
            """    if (! readOnly.empty()) startNote_ = "Your library is open READ ONLY for this session: " + readOnly + ". Everything saved before is intact; free some disk space and restart to make changes.";
    folderLock_.reset();   // MUTANT T2
    return true;""")],
    # T3: the lock artefact counts as content for the N17 emptiness rule
    "T3": [("""            if (! isArtefact (s8 (it->path().filename()))) { first = s8 (it->path().filename()); return false; }""",
            """            { first = s8 (it->path().filename()); return false; }   // MUTANT T3""")],
    # T4: a start that finds an existing store never acquires the data-folder lock (neither before the bootstrap nor
    # later): it runs on StoreLock alone
    "T4": [("""        auto lk = store::DataFolderLock::acquire (dataDir_, op, false, &dataId);
        for (int round = 0;""",
            """        std::error_code me;   // MUTANT T4
        const bool mutantStore = fsys::exists (p8 (dataDir_) / "userdata.sqlite", me);
        store::DataFolderLock::Result mutantSkip; mutantSkip.outcome = store::DataFolderLock::Outcome::Held;
        auto lk = mutantStore ? std::move (mutantSkip) : store::DataFolderLock::acquire (dataDir_, op, false, &dataId);
        for (int round = 0;"""),
           ("""    if (! folderLock_)
    {   // the fallback (StoreLock alone)""",
            """    if (! folderLock_ && false)   // MUTANT T4
    {   // the fallback (StoreLock alone)""")],
}

def main():
    if len(sys.argv) != 3 or sys.argv[1] not in MUTANTS:
        print("usage: make_mutant.py T1|T2|T3|T4 path/to/AppModel.cpp"); return 64
    src = open(sys.argv[2], encoding="utf-8").read()
    for old, new in MUTANTS[sys.argv[1]]:
        if src.count(old) != 1:
            print(f"{sys.argv[1]}: anchor found {src.count(old)} times (need exactly 1): trial not executed"); return 2
        src = src.replace(old, new)
    open(sys.argv[2], "w", encoding="utf-8").write(src)
    print(f"{sys.argv[1]}: mutant applied to {sys.argv[2]}")
    return 0

if __name__ == "__main__":
    sys.exit(main())
