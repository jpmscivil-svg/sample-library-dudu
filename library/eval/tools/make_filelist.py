#!/usr/bin/env python3
"""One-off (WO-L1): freeze Fable's F10a vcsl.json file list, in Fable's order, with per-file SHA-256 from the corpus.

  python3 library/eval/tools/make_filelist.py <F10a vcsl.json> <VCSL checkout at c1ea7bc> library/eval/data/vcsl-f10.json

Keeps every field of Fable's entries and adds "sha256". The source file's own hash must be the one cited in the spec.
"""
import hashlib, json, os, subprocess, sys

SOURCE_SHA256 = "d6f39db343753ea637314ffd483c2253d2ce6e096995beb67e76a42f9c2f04a7"   # F10a vcsl.json (WO-L1 §2)
CORPUS_COMMIT = "c1ea7bcc3c7309650ab0da9d15c9cd1fbc4a4c7e"


def main(src, corpus, out):
    with open(src, "rb") as f:
        raw = f.read()
    if hashlib.sha256(raw).hexdigest() != SOURCE_SHA256:
        sys.exit("source vcsl.json hash differs from F10a")
    head = subprocess.run(["git", "-C", corpus, "rev-parse", "HEAD"], capture_output=True, text=True, check=True).stdout.strip()
    if head != CORPUS_COMMIT:
        sys.exit(f"corpus at {head}, expected {CORPUS_COMMIT}")
    files = []
    for m in json.loads(raw):
        p = os.path.join(corpus, *m["rel"].split("/"))
        with open(p, "rb") as f:
            e = dict(m); e["sha256"] = hashlib.sha256(f.read()).hexdigest()
        files.append(e)
    doc = {"corpus": "https://github.com/sgossner/VCSL", "corpus_commit": CORPUS_COMMIT, "licence": "CC0-1.0",
           "source": "F10a vcsl.json (Fable, 5 Dec 2026)", "source_sha256": SOURCE_SHA256,
           "preparation": "first 30 s, first 8 channels averaged to mono", "files": files}
    with open(out, "w", encoding="utf-8") as f:
        json.dump(doc, f, indent=0, ensure_ascii=False, sort_keys=True); f.write("\n")
    print(f"{len(files)} files -> {out}")


if __name__ == "__main__":
    main(*sys.argv[1:4])
