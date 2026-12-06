#!/usr/bin/env python3
"""Generate the committed odd-one-out triplet list (WO-L1 §3 T), seeded and deterministic.

  python3 library/eval/tools/gen_triplets.py [library/eval/data/vcsl-f10.json] [library/eval/data/triplets.json]

For every round-robin sibling group (files identical except the rrN token), in sorted group order: two siblings drawn
with random.Random(17), plus one "odd" file from the SAME folder whose name differs in something other than the rr token
(a different note, articulation or velocity), so the triplet has a known answer: the odd file. Groups whose folder holds
no such file are skipped. The list is bound to the file list by its SHA-256.
"""
import collections, hashlib, json, os, random, sys
sys.path.insert(0, os.path.join(os.path.dirname(os.path.abspath(__file__)), ".."))
import sldeval as E  # noqa: E402


def generate(filelist):
    with open(filelist, "rb") as f: raw = f.read()
    files = json.loads(raw)["files"]
    lab = [E.labels(f["rel"]) for f in files]
    groups = collections.defaultdict(list); by_folder = collections.defaultdict(list)
    for i, m in enumerate(lab):
        by_folder[m["folder"]].append(i)
        if m["rr"] is not None: groups[m["stem_rr"]].append(i)
    rng = random.Random(E.TRIPLET_SEED); out = []
    for stem in sorted(groups):
        g = sorted(groups[stem])
        if len(g) < 2: continue
        a, b = sorted(rng.sample(g, 2))
        odd = [j for j in by_folder[lab[a]["folder"]] if lab[j]["stem_rr"] != stem]
        if not odd: continue
        o = rng.choice(sorted(odd))
        out.append({"sibling_a": a, "sibling_b": b, "odd": o, "sibling_a_rel": files[a]["rel"],
                    "sibling_b_rel": files[b]["rel"], "odd_rel": files[o]["rel"]})
    return {"seed": E.TRIPLET_SEED, "filelist_sha256": hashlib.sha256(raw).hexdigest(),
            "rule": "two round-robin siblings + one same-folder file with a different rr-stripped name; the odd file is the answer",
            "triplets": out}


if __name__ == "__main__":
    src = sys.argv[1] if len(sys.argv) > 1 else E.DEFAULT_FILELIST
    dst = sys.argv[2] if len(sys.argv) > 2 else E.DEFAULT_TRIPLETS
    doc = generate(src)
    with open(dst, "w", encoding="utf-8") as f:
        json.dump(doc, f, indent=0, sort_keys=True, ensure_ascii=False); f.write("\n")
    print(f"{len(doc['triplets'])} triplets -> {dst}")
