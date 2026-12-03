# L0b WP6: fetches a publicly licensed corpus listed in a manifest (tests/corpora/*.json) at its pinned commit, into an
# EMPTY destination folder, and verifies the licence file and every file's SHA-256. Exit 1 on any mismatch.
# Only the listed files are fetched (partial clone, no other blobs). Writes manifest.json + LICENSE next to the files.
import hashlib, json, os, shutil, subprocess, sys, tempfile
man = json.load(open(sys.argv[1])); dest = sys.argv[2]
os.makedirs(dest, exist_ok=True)
if os.listdir(dest): sys.exit("destination not empty: " + dest)
work = tempfile.mkdtemp(prefix="sld-corpus-")
env = dict(os.environ, GIT_LFS_SKIP_SMUDGE="1")
def git(*a): subprocess.run(["git", "-C", work, "-c", "core.autocrlf=false", "-c", "core.eol=lf"] + list(a), check=True, env=env, stdout=subprocess.DEVNULL)
git("init", "-q"); git("remote", "add", "origin", man["source"])
git("-c", "protocol.version=2", "fetch", "-q", "--depth", "1", "--filter=blob:none", "origin", man["commit"])
paths = ["LICENSE"] + [e["rel"] for e in man["entries"]]
# N20: the checkout lazily fetches the listed blobs; a transient network failure there failed a Windows CI run, so it is
# retried (3 attempts). Integrity is unaffected: every file's SHA-256 is verified below either way.
import time
for attempt in range(3):
    # N20: no line-ending conversion (a retried checkout on Windows produced a converted LICENSE), and a retry
    # overwrites anything a failed attempt left behind (-f)
    r = subprocess.run(["git", "-C", work, "-c", "core.autocrlf=false", "-c", "core.eol=lf", "checkout", "-q", "-f", man["commit"], "--"] + paths, env=env)
    if r.returncode == 0: break
    print(f"checkout attempt {attempt + 1} failed (exit {r.returncode}); retrying", flush=True)
    time.sleep(15 * (attempt + 1))
else:
    sys.exit("checkout of the listed files failed 3 times")
bad = 0
def sha(p): return hashlib.sha256(open(p, "rb").read()).hexdigest()
if sha(os.path.join(work, "LICENSE")) != man["licence_file_sha256"]: print("LICENSE differs"); bad += 1
for e in man["entries"]:
    src = os.path.join(work, e["rel"]); dst = os.path.join(dest, e["rel"])
    os.makedirs(os.path.dirname(dst), exist_ok=True); shutil.copyfile(src, dst)
    if os.path.getsize(dst) != e["size"] or sha(dst) != e["sha256"]: print("MISMATCH", e["rel"]); bad += 1
shutil.copyfile(os.path.join(work, "LICENSE"), os.path.join(dest, "LICENSE"))
json.dump(man, open(os.path.join(dest, "manifest.json"), "w"), indent=1)
shutil.rmtree(work, ignore_errors=True)
print(f"{len(man['entries'])} files, licence {man['licence']}, {bad} mismatches")
sys.exit(1 if bad else 0)
