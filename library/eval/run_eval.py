#!/usr/bin/env python3
"""WO-L1 similarity evaluation harness.

  python3 library/eval/run_eval.py --corpus <VCSL checkout> --method <v1|D1|D2|D3|path/to/plugin.py> --out <file.json>

Exit 0 on success. Any missing file, hash mismatch or failure exits non-zero with a message, and no JSON is written.
See library/eval/README.md for the protocol and the JSON schema (sld-eval/1).
"""
import argparse
import collections
import os
import random
import sys
import time

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import numpy as np  # noqa: E402

import sldeval as E  # noqa: E402


def library_commit():
    import subprocess
    r = subprocess.run(["git", "-C", E.REPO, "rev-parse", "HEAD"], capture_output=True, text=True)
    if r.returncode == 0 and r.stdout.strip():
        return r.stdout.strip()
    return os.environ.get("GITHUB_SHA", "unknown")


def evaluate(corpus, method, filelist=E.DEFAULT_FILELIST, triplets_path=E.DEFAULT_TRIPLETS, build_dir=None, cxx=None,
             log=lambda *a: None):
    t0 = time.time()
    doc, filelist_sha = E.load_filelist(filelist)
    E.check_corpus_commit(corpus, doc.get("corpus_commit"))
    files = doc["files"]
    N = len(files)
    if N < 2:
        raise E.EvalError("file list needs at least 2 files")
    so, compiler = E.build_library(build_dir or os.path.join(E.HERE, ".build"), cxx or os.environ.get("CXX", "g++"))
    shipped = E.Shipped(so)
    lab = [E.labels(f["rel"]) for f in files]

    # ---- descriptors of every original (index), with the method's preparation / post / weights
    V = []
    for i, f in enumerate(files):
        x, rate = E.load_verified(corpus, f)
        if len(x) == 0 or not np.isfinite(x).all():
            raise E.EvalError(f"unreadable or non-finite audio: {f['rel']}")
        V.append(method.vector(shipped, x, rate, i))
        if (i + 1) % 250 == 0:
            log(f"  descriptors {i + 1}/{N}")
    ix = E.Index(shipped, V)
    w = method.weights

    # ---- R. round-robin sibling retrieval (exp1: E-F2 evaluate(), within_folder())
    groups = collections.defaultdict(list)
    for i, m in enumerate(lab):
        if m["rr"] is not None:
            groups[m["stem_rr"]].append(i)
    groups = {k: v for k, v in groups.items() if len(v) >= 2}
    q_idx = [i for v in groups.values() for i in v]
    if not q_idx:
        raise E.EvalError("no round-robin sibling groups in the file list")
    p1, rprec, p1f = [], [], []
    for i in q_idx:
        sib = set(groups[lab[i]["stem_rr"]]) - {i}
        k = max(10, len(sib))
        keys, _ = ix.query(V[i], k, w, i)
        p1.append(1.0 if keys and keys[0] in sib else 0.0)
        rprec.append(len(set(keys[:len(sib)]) & sib) / len(sib))
        allkeys, _ = ix.query(V[i], N, w, i)
        same = {j for j in range(N) if j != i and lab[j]["folder"] == lab[i]["folder"]}
        fk = [j for j in allkeys if j in same][:k] or allkeys[:k]
        p1f.append(1.0 if fk and fk[0] in sib else 0.0)
    inst_q = [lab[i]["inst"] for i in q_idx]
    fam = collections.defaultdict(list)
    for i, h in zip(q_idx, p1):
        fam[lab[i]["family"]].append(h)
    siblings = {
        "p_at_1": float(np.mean(p1)),
        "r_precision": float(np.mean(rprec)),
        "p_at_1_same_folder": float(np.mean(p1f)),
        "per_family": {f: {"p_at_1": float(np.mean(v)), "n": len(v)} for f, v in sorted(fam.items())},
        "n_queries": len(q_idx),
        "n_groups": len(groups),
        "ci95": E.cluster_bootstrap(E.clusters_of(zip(inst_q, p1))),
        "ci95_r_precision": E.cluster_bootstrap(E.clusters_of(zip(inst_q, rprec))),
        "ci95_same_folder": E.cluster_bootstrap(E.clusters_of(zip(inst_q, p1f))),
    }
    log(f"  siblings P@1={siblings['p_at_1']:.3f} same-folder={siblings['p_at_1_same_folder']:.3f}")

    # ---- T. odd-one-out triplets (committed list, tools/gen_triplets.py)
    tri = load_triplets(triplets_path, files, filelist_sha)
    dist_cache = {}

    def dists(a):
        if a not in dist_cache:
            keys, d = ix.query(V[a], N, w, -1)
            dist_cache[a] = dict(zip(keys, d))
        return dist_cache[a]

    tri_hits = []
    for t in tri:
        s1, s2, o = t["sibling_a"], t["sibling_b"], t["odd"]
        d12 = dists(s1)[s2]
        ok = d12 < dists(s1)[o] and d12 < dists(s2)[o]
        tri_hits.append((lab[s1]["inst"], lab[s1]["family"], 1.0 if ok else 0.0))
    tfam = collections.defaultdict(list)
    for _, f, h in tri_hits:
        tfam[f].append(h)
    triplets = {
        "accuracy": float(np.mean([h for _, _, h in tri_hits])) if tri_hits else 0.0,
        "per_family": {f: {"accuracy": float(np.mean(v)), "n": len(v)} for f, v in sorted(tfam.items())},
        "n": len(tri_hits),
        "ci95": E.cluster_bootstrap(E.clusters_of((c, h) for c, _, h in tri_hits)),
    }
    log(f"  triplets accuracy={triplets['accuracy']:.3f} (n={triplets['n']})")

    # ---- I. invariance (exp1: E-F1)
    sample = random.Random(E.INVARIANCE_SEED).sample(range(N), min(E.INVARIANCE_N, N))
    res = collections.defaultdict(lambda: {"top1": [], "rank": [], "ratio": [], "inst": []})
    for c, i in enumerate(sample):
        x, rate = E.load_verified(corpus, files[i])     # re-verified: the bytes must still match the pinned hash
        _, d_nn = ix.query(V[i], 1, w, i)
        d_nn = d_nn[0] if d_nn else 0.0
        for name, tr in E.transforms(x, rate).items():
            if tr is None:
                continue
            v = method.vector(shipped, tr[0], tr[1], i)
            keys, dist = ix.query(v, N, w, -1)
            r = keys.index(i)
            e = res[name]
            e["top1"].append(1.0 if r == 0 else 0.0)
            e["rank"].append(r + 1)
            e["ratio"].append(dist[r] / max(d_nn, 1e-9))
            e["inst"].append(lab[i]["inst"])
        if (c + 1) % 50 == 0:
            log(f"  invariance {c + 1}/{len(sample)}")
    invariance = {}
    for name, e in res.items():
        invariance[name] = {
            "top1": float(np.mean(e["top1"])),
            "median_rank": float(np.median(e["rank"])),
            "p90_rank": float(np.percentile(e["rank"], 90)),
            "median_ratio": float(np.median(e["ratio"])),
            "n": len(e["top1"]),
            "ci95": E.cluster_bootstrap(E.clusters_of(zip(e["inst"], e["top1"]))),
        }

    return {
        "schema": E.SCHEMA,
        "method": method.name,
        "provenance": {
            "corpus_commit": doc.get("corpus_commit"),
            "filelist_sha256": filelist_sha,
            "library_commit": library_commit(),
            "compiler": compiler,
            "wall_s": time.time() - t0,
        },
        "invariance": invariance,
        "siblings": siblings,
        "triplets": triplets,
    }


def load_triplets(path, files, filelist_sha):
    import json
    if not os.path.isfile(path):
        raise E.EvalError(f"missing triplet list: {path}")
    try:
        with open(path, encoding="utf-8") as f:
            doc = json.load(f)
        tri = doc["triplets"]
    except (ValueError, KeyError) as e:
        raise E.EvalError(f"malformed triplet list {path}: {e}")
    if doc.get("filelist_sha256") != filelist_sha:
        raise E.EvalError(f"triplet list {path} was generated for another file list")
    if not isinstance(tri, list) or not tri:
        raise E.EvalError(f"triplet list {path} has no triplets")
    seen = set()
    for t in tri:
        if not isinstance(t, dict):
            raise E.EvalError(f"triplet list {path}: entry is not an object: {t!r}")
        for k in ("sibling_a", "sibling_b", "odd"):
            j = t.get(k)
            if type(j) is not int or not 0 <= j < len(files) or files[j]["rel"] != t.get(k + "_rel"):
                raise E.EvalError(f"triplet list {path} does not match the file list at {t!r}")
        a, b, o = t["sibling_a"], t["sibling_b"], t["odd"]
        if len({a, b, o}) != 3:
            raise E.EvalError(f"triplet list {path}: a triplet repeats a member at {t!r}")
        key = (min(a, b), max(a, b), o)
        if key in seen:
            raise E.EvalError(f"triplet list {path}: repeated triplet at {t!r}")
        seen.add(key)
    return tri


def main(argv=None):
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--corpus", required=True, help="VCSL checkout at the pinned commit")
    ap.add_argument("--method", required=True, help="v1, D1, D2, D3 or a path to a .py plugin")
    ap.add_argument("--out", required=True, help="output JSON")
    ap.add_argument("--filelist", default=E.DEFAULT_FILELIST, help=argparse.SUPPRESS)
    ap.add_argument("--triplets", default=E.DEFAULT_TRIPLETS, help=argparse.SUPPRESS)
    ap.add_argument("--build-dir", default=None, help="where the shipped descriptor is compiled (default library/eval/.build)")
    ap.add_argument("--quiet", action="store_true")
    a = ap.parse_args(argv)
    log = (lambda *m: None) if a.quiet else (lambda *m: print(*m, file=sys.stderr, flush=True))
    try:
        method = E.load_method(a.method)
        log(f"WO-L1 eval: method {method.name}, corpus {a.corpus}")
        result = evaluate(a.corpus, method, a.filelist, a.triplets, a.build_dir, log=log)
        text = E.dumps(result)
        out_dir = os.path.dirname(os.path.abspath(a.out))
        os.makedirs(out_dir, exist_ok=True)
        tmp = os.path.abspath(a.out) + f".tmp{os.getpid()}"
        with open(tmp, "w", encoding="utf-8") as f:
            f.write(text)
        os.replace(tmp, a.out)
    except E.EvalError as e:
        print(f"run_eval: error: {e}", file=sys.stderr)
        return 2
    except Exception as e:  # noqa: BLE001 - never a partial JSON, always a message
        import traceback
        traceback.print_exc()
        print(f"run_eval: failure: {e!r}", file=sys.stderr)
        return 3
    log(f"wrote {a.out}")
    return 0


if __name__ == "__main__":
    sys.exit(main())
