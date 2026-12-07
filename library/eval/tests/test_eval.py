"""Author's tests for the WO-L1 harness. They need g++, numpy, scipy and soundfile, but not the VCSL corpus: a small
synthetic corpus is written to a temporary directory. Run: python3 -m unittest discover -s library/eval/tests -v
"""
import hashlib
import json
import os
import subprocess
import sys
import tempfile
import unittest

import numpy as np

EVAL = os.path.normpath(os.path.join(os.path.dirname(os.path.abspath(__file__)), ".."))
sys.path.insert(0, EVAL)
import sldeval as E  # noqa: E402
import check_rules  # noqa: E402
from tools import gen_triplets  # noqa: E402

RUN = os.path.join(EVAL, "run_eval.py")
F10_TRANSFORMS = {"gain -12 dB", "polarity inverted", "25 ms leading silence", "200 ms leading silence",
                  "1 s trailing silence", "resampled 44100->48000", "resampled 48000->44100",
                  "resampled x2 (e.g. 44.1k->88.2k)", "16-bit requantised"}


def jload(p):
    with open(p, encoding="utf-8") as f:
        return json.load(f)


def jdump(d, p):
    with open(p, "w", encoding="utf-8") as f:
        json.dump(d, f)


def tone(f0, decay, rate, seconds, noise, seed):
    rng = np.random.default_rng(seed)
    t = np.arange(int(rate * seconds)) / rate
    x = np.exp(-t / decay) * (np.sin(2 * np.pi * f0 * t) + 0.3 * np.sin(2 * np.pi * 2.7 * f0 * t))
    x += noise * rng.standard_normal(len(t)) * np.exp(-t / (decay / 3))
    return (0.5 * x / np.max(np.abs(x))).astype(np.float32)


def make_corpus(root, stereo_every=3):
    """Two families, several instruments, folders with round-robin siblings (rr1/rr2) at several notes."""
    import soundfile as sf
    rels, k = [], 0
    for fam, kind in (("Idiophones", 0.08), ("Membranophones", 0.6)):
        for inst in range(3):
            for art in ("Hit", "Rim"):
                for note, f0 in (("C3", 130.8), ("G3", 196.0), ("C4", 261.6)):
                    for rr in (1, 2):
                        rate = 48000 if (inst == 2 and art == "Rim") else 44100
                        rel = f"{fam}/Struck/Inst{inst}/{art}/I{inst}_{art}_{note}_rr{rr}.wav"
                        x = tone(f0 * (1 + 0.37 * inst) * (1.6 if art == "Rim" else 1.0), 0.15 + 0.2 * inst, rate,
                                 0.6, kind, seed=1000 * inst + 10 * rr + int(f0))
                        if k % stereo_every == 0:
                            x = np.stack([x, 0.9 * x], axis=1)
                        p = os.path.join(root, *rel.split("/"))
                        os.makedirs(os.path.dirname(p), exist_ok=True)
                        sf.write(p, x, rate, subtype="PCM_16")
                        rels.append(rel)
                        k += 1
    return sorted(rels)


def write_lists(root, rels, d):
    files = []
    for r in rels:
        with open(os.path.join(root, *r.split("/")), "rb") as f:
            files.append(dict(rel=r, sha256=hashlib.sha256(f.read()).hexdigest()))
    fl = os.path.join(d, "files.json")
    with open(fl, "w") as f:
        json.dump({"corpus_commit": None, "files": files}, f)
    tr = os.path.join(d, "triplets.json")
    with open(tr, "w") as f:
        json.dump(gen_triplets.generate(fl), f)
    return fl, tr


class Harness(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.tmp = tempfile.TemporaryDirectory()
        cls.dir = cls.tmp.name
        cls.corpus = os.path.join(cls.dir, "corpus")
        cls.rels = make_corpus(cls.corpus)
        cls.filelist, cls.triplets = write_lists(cls.corpus, cls.rels, cls.dir)
        cls.build = os.path.join(cls.dir, "build")
        cls.runs = {}

    @classmethod
    def tearDownClass(cls):
        cls.tmp.cleanup()

    def run_eval(self, method, out, corpus=None, filelist=None, triplets=None):
        cmd = [sys.executable, RUN, "--corpus", corpus or self.corpus, "--method", method, "--out", out, "--quiet",
               "--filelist", filelist or self.filelist, "--triplets", triplets or self.triplets, "--build-dir", self.build]
        return subprocess.run(cmd, capture_output=True, text=True)

    def result(self, method):
        if method not in self.runs:
            out = os.path.join(self.dir, f"{os.path.basename(method)}.json")
            r = self.run_eval(method, out)
            self.assertEqual(r.returncode, 0, r.stderr)
            self.runs[method] = out
        return self.runs[method]

    # ---- schema and interface
    def test_schema(self):
        d = jload(self.result("v1"))
        self.assertEqual(d["schema"], "sld-eval/1")
        self.assertEqual(d["method"], "v1")
        self.assertEqual(set(d), {"schema", "method", "provenance", "invariance", "siblings", "triplets"})
        self.assertTrue({"corpus_commit", "filelist_sha256", "library_commit", "compiler", "wall_s"} <= set(d["provenance"]))
        self.assertEqual(set(d["invariance"]), F10_TRANSFORMS)
        for e in d["invariance"].values():
            self.assertTrue({"top1", "median_rank", "p90_rank", "median_ratio", "n", "ci95"} <= set(e))
            self.assertLessEqual(e["ci95"][0], e["ci95"][1])
        s = d["siblings"]
        self.assertTrue({"p_at_1", "r_precision", "p_at_1_same_folder", "per_family", "n_queries", "ci95"} <= set(s))
        self.assertEqual(set(s["per_family"]), {"Idiophones", "Membranophones"})
        self.assertEqual(s["n_queries"], len(self.rels))
        t = d["triplets"]
        self.assertTrue({"accuracy", "per_family", "n", "ci95"} <= set(t))
        self.assertGreater(t["n"], 0)

    def test_keys_sorted_and_rounded(self):
        with open(self.result("v1"), encoding="utf-8") as f:
            text = f.read()
        d = json.loads(text)
        self.assertEqual(text, json.dumps(d, sort_keys=True, indent=1, ensure_ascii=False) + "\n")

        def walk(o):
            if isinstance(o, float):
                self.assertEqual(o, round(o, 6))
            elif isinstance(o, dict):
                for v in o.values():
                    walk(v)
            elif isinstance(o, list):
                for v in o:
                    walk(v)
        walk(d)

    def test_deterministic(self):
        out2 = os.path.join(self.dir, "v1-again.json")
        r = self.run_eval("v1", out2)
        self.assertEqual(r.returncode, 0, r.stderr)
        ok, _ = check_rules.rule_determinism(self.result("v1"), out2)
        self.assertTrue(ok)

    def test_shipped_is_sane_and_variants_differ(self):
        v1 = jload(self.result("v1"))
        self.assertEqual(v1["invariance"]["polarity inverted"]["top1"], 1.0)    # inversion gives the same descriptor
        for m in ("D1", "D2", "D3"):
            d = jload(self.result(m))
            self.assertEqual(d["method"], m)
            self.assertNotEqual(d["siblings"], v1["siblings"], m)

    def write_plugin(self, name, body):
        p = os.path.join(self.dir, name + ".py")
        with open(p, "w") as f:
            f.write("import numpy as np\n" + body)
        return p

    def test_plugin_each_part_is_used(self):
        # one plugin per part, each changing only that part: every one must change the result on its own
        v1 = jload(self.result("v1"))
        plugins = {
            "plug_prepare": "def prepare(x, rate):\n    return np.ascontiguousarray(x[::-1]), rate\n",
            "plug_post": "def post(v):\n    v = v.copy(); v[16:24] = 0; return v\n",
            "plug_weights": "weights = (1, 0.25, 4)\n",
        }
        for name, body in plugins.items():
            d = jload(self.result(self.write_plugin(name, body)))
            self.assertEqual(d["method"], "plugin:" + name)
            self.assertNotEqual(d["siblings"], v1["siblings"], name)

    def test_method_vector_applies_prepare_and_post(self):
        # direct check of Method.vector: prepare's output is what is described, then post is applied to that vector
        so, _ = E.build_library(self.build)
        shipped = E.Shipped(so)
        x, rate = E.load_verified(self.corpus, jload(self.filelist)["files"][0])
        calls = []

        def prepare(y, r):
            calls.append(("prepare", len(y), r))
            return y[::-1], r

        def post(v):
            calls.append(("post",))
            return v * 2

        want = shipped.desc(np.ascontiguousarray(x[::-1]), rate)
        got = E.Method("t", prepare=prepare).vector(shipped, x, rate, 0)
        np.testing.assert_array_equal(got, want)
        self.assertFalse(np.array_equal(want, shipped.desc(x, rate)))      # the test input is sensitive to prepare
        got = E.Method("t", prepare=prepare, post=post).vector(shipped, x, rate, 0)
        np.testing.assert_array_equal(got, (want * 2).astype(np.float32))
        self.assertEqual(calls, [("prepare", len(x), rate), ("prepare", len(x), rate), ("post",)])

    def test_identity_plugin_equals_v1(self):
        p = os.path.join(self.dir, "plug_identity.py")
        with open(p, "w") as f:
            f.write("def prepare(x, rate):\n    return x, rate\ndef post(v):\n    return v\nweights = (1, 1, 1)\n")
        a, b = jload(self.result(p)), jload(self.result("v1"))
        for k in ("invariance", "siblings", "triplets"):
            self.assertEqual(a[k], b[k], k)

    # ---- failures: non-zero exit, message, never a JSON
    def assertFails(self, r, out, text):
        self.assertNotEqual(r.returncode, 0)
        self.assertIn(text, r.stderr)
        self.assertFalse(os.path.exists(out))

    def test_missing_file(self):
        out = os.path.join(self.dir, "missing.json")
        fl = os.path.join(self.dir, "files-missing.json")
        d = jload(self.filelist)
        d["files"].append({"rel": "Idiophones/Struck/Nope/x_rr1.wav", "sha256": "0" * 64})
        jdump(d, fl)
        self.assertFails(self.run_eval("v1", out, filelist=fl), out, "missing corpus file")

    def test_hash_mismatch(self):
        out = os.path.join(self.dir, "mismatch.json")
        fl = os.path.join(self.dir, "files-bad.json")
        d = jload(self.filelist)
        d["files"][3]["sha256"] = "f" * 64
        jdump(d, fl)
        self.assertFails(self.run_eval("v1", out, filelist=fl), out, "hash mismatch")

    def test_unknown_method_and_bad_plugin(self):
        out = os.path.join(self.dir, "bad.json")
        self.assertFails(self.run_eval("v2", out), out, "unknown method")
        p = os.path.join(self.dir, "plug_broken.py")
        with open(p, "w") as f:
            f.write("def post(v):\n    return v[:5]\n")
        self.assertFails(self.run_eval(p, out), out, "32 finite floats")

    def test_missing_corpus_and_triplet_binding(self):
        out = os.path.join(self.dir, "nocorpus.json")
        self.assertFails(self.run_eval("v1", out, corpus=os.path.join(self.dir, "nope")), out, "corpus directory not found")
        tr = os.path.join(self.dir, "tri-other.json")
        d = jload(self.triplets)
        d["filelist_sha256"] = "0" * 64
        jdump(d, tr)
        self.assertFails(self.run_eval("v1", out, triplets=tr), out, "another file list")

    def test_triplet_list_rejects_empty_and_repeats(self):
        out = os.path.join(self.dir, "tri-bad.json")
        base = jload(self.triplets)
        t0 = base["triplets"][0]
        cases = {
            "no triplets": [],
            "repeats a member": [dict(t0, odd=t0["sibling_a"], odd_rel=t0["sibling_a_rel"])] + base["triplets"][1:],
            "repeated triplet": base["triplets"] + [dict(t0)],
        }
        swapped = dict(t0, sibling_a=t0["sibling_b"], sibling_b=t0["sibling_a"], sibling_a_rel=t0["sibling_b_rel"],
                       sibling_b_rel=t0["sibling_a_rel"])
        cases["repeated triplet "] = base["triplets"] + [swapped]           # same triplet, siblings swapped
        for text, tri in cases.items():
            tr = os.path.join(self.dir, "tri-case.json")
            jdump(dict(base, triplets=tri), tr)
            self.assertFails(self.run_eval("v1", out, triplets=tr), out, text.strip())

    def test_file_replaced_during_run_is_caught(self):
        # the invariance pass decodes re-verified bytes: replacing a WAV after indexing stops the run
        import shutil
        import run_eval
        corpus = os.path.join(self.dir, "corpus-race")
        shutil.copytree(self.corpus, corpus)
        files = jload(self.filelist)["files"]
        victim = os.path.join(corpus, *files[0]["rel"].split("/"))

        def log(msg):
            if "triplets accuracy" in msg:          # after indexing and before the invariance pass
                import soundfile as sf
                x, r = sf.read(victim)
                sf.write(victim, x * 0.5, r, subtype="PCM_16")

        orig = E.INVARIANCE_N
        try:
            E.INVARIANCE_N = len(files)                    # every file is re-read
            with self.assertRaisesRegex(E.EvalError, "hash mismatch"):
                run_eval.evaluate(corpus, E.load_method("v1"), self.filelist, self.triplets, self.build, log=log)
        finally:
            E.INVARIANCE_N = orig

    def test_corpus_commit_checked_for_git_checkouts(self):
        g = os.path.join(self.dir, "gitcorpus")
        os.makedirs(g)
        subprocess.run(["git", "init", "-q", g], check=True)
        with self.assertRaises(E.EvalError):
            E.check_corpus_commit(g, "c1ea7bcc3c7309650ab0da9d15c9cd1fbc4a4c7e")


class Units(unittest.TestCase):
    def test_labels_match_fable(self):
        m = E.labels("Membranophones/Struck Membranophones/Tom 2/TomL_rimS_v4_rr2_Mid.wav")
        self.assertEqual(m["rr"], 2)
        self.assertEqual(m["stem_rr"], "Membranophones/Struck Membranophones/Tom 2/TomL_rimS_v4_Mid")
        self.assertEqual(m["inst"], "Membranophones/Struck Membranophones/Tom 2")
        self.assertEqual(m["family"], "Membranophones")

    def test_frozen_filelist(self):
        doc, sha = E.load_filelist(E.DEFAULT_FILELIST)
        self.assertEqual(len(doc["files"]), 1875)
        self.assertEqual(doc["corpus_commit"], "c1ea7bcc3c7309650ab0da9d15c9cd1fbc4a4c7e")
        self.assertEqual(doc["source_sha256"], "d6f39db343753ea637314ffd483c2253d2ce6e096995beb67e76a42f9c2f04a7")
        for f in doc["files"]:     # Fable's labels are reproduced by the harness's parser
            m = E.labels(f["rel"])
            self.assertEqual((m["inst"], m["folder"], m["rr"], m["stem_rr"]), (f["inst"], f["folder"], f["rr"], f["stem_rr"]))
        tri = jload(E.DEFAULT_TRIPLETS)
        self.assertEqual(tri["filelist_sha256"], sha)
        self.assertEqual(tri, json.loads(json.dumps(gen_triplets.generate(E.DEFAULT_FILELIST))))   # regenerates identically

    def test_bootstrap(self):
        c = {"a": (8, 10), "b": (2, 10), "c": (5, 5)}
        lo, hi = E.cluster_bootstrap(c)
        self.assertEqual([lo, hi], E.cluster_bootstrap(c))
        self.assertTrue(0 <= lo <= 15 / 25 <= hi <= 1)
        self.assertEqual(E.cluster_bootstrap({"a": (3, 3)}), [1.0, 1.0])

    def test_transform_names(self):
        x = np.zeros(4410, np.float32)
        x[10] = 1
        names = set(E.transforms(x, 44100.0)) | set(E.transforms(x, 48000.0))
        self.assertEqual(names, F10_TRANSFORMS)

    def test_check_rules(self):
        v1 = {"method": "v1", "invariance": {k: {"top1": v} for k, v in check_rules.REPRO_INVARIANCE.items()},
              "siblings": {"p_at_1": 0.585, "p_at_1_same_folder": 0.613, "ci95": [0.5, 0.7]}}
        self.assertTrue(check_rules.rule_reproduction(v1)[0])
        v1["siblings"]["p_at_1"] = 0.6
        self.assertFalse(check_rules.rule_reproduction(v1)[0])
        prov = {"corpus_commit": "c", "filelist_sha256": "f", "library_commit": "l", "compiler": "g"}
        v1["provenance"] = prov

        def var(m, p, ci, **pv):
            return {"method": m, "provenance": dict(prov, **pv), "siblings": {"p_at_1": p, "ci95": ci}}
        good = [var("D1", 0.4, [0.3, 0.5]), var("D2", 0.3, [0.2, 0.4]), var("D3", 0.01, [0.0, 0.02])]
        self.assertTrue(check_rules.rule_discrimination(v1, good)[0])
        self.assertFalse(check_rules.rule_discrimination(v1, good[:2] + [var("D3", 0.5, [0.4, 0.61])])[0])  # overlaps v1
        self.assertFalse(check_rules.rule_discrimination(v1, [good[0], good[0], good[2]])[0])   # D1 twice, no D2
        self.assertFalse(check_rules.rule_discrimination(v1, good[:2])[0])                      # D3 missing
        self.assertFalse(check_rules.rule_discrimination(v1, [good[0], good[1], var("D1", 0.01, [0.0, 0.02])])[0])
        for k in check_rules.SAME_RUN_PROVENANCE:                                               # another run's file
            self.assertFalse(check_rules.rule_discrimination(v1, good[:2] + [var("D3", 0.01, [0.0, 0.02], **{k: "x"})])[0], k)

    def test_isolation_sees_renames_out_of_scope(self):
        with tempfile.TemporaryDirectory() as g:
            def git(*a):
                subprocess.run(["git", "-c", "user.name=t", "-c", "user.email=t@t", *a], cwd=g, check=True,
                               capture_output=True)
            git("init", "-q")
            os.makedirs(os.path.join(g, "library", "src"))
            os.makedirs(os.path.join(g, "library", "eval"))
            with open(os.path.join(g, "library", "src", "keep.cpp"), "w") as f:
                f.write("int x = 1;\n" * 50)
            git("add", "-A")
            git("commit", "-q", "-m", "base")
            base = subprocess.run(["git", "rev-parse", "HEAD"], cwd=g, capture_output=True, text=True).stdout.strip()
            git("mv", "library/src/keep.cpp", "library/eval/keep.cpp")     # unchanged move into the allowed path
            git("commit", "-q", "-m", "move")
            ok, bad = check_rules.rule_isolation(base, cwd=g)
            self.assertFalse(ok)
            self.assertIn("library/src/keep.cpp", bad)

    def test_filelist_hash_ignores_crlf(self):
        with open(E.DEFAULT_FILELIST, "rb") as f:
            raw = f.read()
        self.assertNotIn(b"\r\n", raw)
        self.assertEqual(E.filelist_digest(raw), hashlib.sha256(raw).hexdigest())    # unchanged for the LF file
        with tempfile.TemporaryDirectory() as d:
            p = os.path.join(d, "crlf.json")
            with open(p, "wb") as f:
                f.write(raw.replace(b"\n", b"\r\n"))
            self.assertEqual(E.load_filelist(p)[1], jload(E.DEFAULT_TRIPLETS)["filelist_sha256"])

if __name__ == "__main__":
    unittest.main()
