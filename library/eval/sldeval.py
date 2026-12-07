"""WO-L1 similarity evaluation harness: shared code (loader, shipped-descriptor bindings, labels, metrics, bootstrap).

Protocol follows Fable's F10a scripts (common.py, exp1.py; sha256 of exp1.py 12a86734...83). Where this file mirrors a line
of exp1.py, the comment names it as "exp1:<what>".
"""
import collections
import ctypes
import hashlib
import importlib.util
import json
import os
import random
import re
import subprocess
import sys

import numpy as np

HERE = os.path.dirname(os.path.abspath(__file__))
REPO = os.path.normpath(os.path.join(HERE, "..", ".."))
SRC = os.path.join(REPO, "library", "src")
DESCRIPTOR_SOURCES = [os.path.join(SRC, "similarity", "Descriptor.cpp"), os.path.join(HERE, "wrap.cpp")]
DESCRIPTOR_HEADERS = [os.path.join(SRC, "similarity", "Descriptor.h"), os.path.join(SRC, "util", "Base64.h")]
DEFAULT_FILELIST = os.path.join(HERE, "data", "vcsl-f10.json")
DEFAULT_TRIPLETS = os.path.join(HERE, "data", "triplets.json")
SCHEMA = "sld-eval/1"
DIMS = 32
TIMBRE = list(range(0, 16))
INVARIANCE_SEED, INVARIANCE_N = 11, 300          # exp1: rng = random.Random(11); rng.sample(range(N), 300)
BOOT_SEED, BOOT_N = 13, 1000                     # WO-L1 §3 Uncertainty
D3_SEED = 23                                     # fixed seed of the D3 timbre shuffle
TRIPLET_SEED = 17                                # fixed seed of the committed triplet list (tools/gen_triplets.py)


class EvalError(Exception):
    """Any condition that must stop the run without writing a JSON."""


# ---------------------------------------------------------------- shipped descriptor (compiled unmodified)
def _sha256_file(path):
    h = hashlib.sha256()
    with open(path, "rb") as f:
        for b in iter(lambda: f.read(1 << 20), b""):
            h.update(b)
    return h.hexdigest()


def compiler_version(cxx):
    try:
        out = subprocess.run([cxx, "--version"], capture_output=True, text=True, check=True).stdout
    except (OSError, subprocess.CalledProcessError) as e:
        raise EvalError(f"compiler {cxx!r} not usable: {e}")
    return out.splitlines()[0].strip()


def build_library(build_dir, cxx="g++"):
    """Compile Descriptor.cpp + wrap.cpp into a shared library keyed by the hash of the sources and the compiler."""
    for p in DESCRIPTOR_SOURCES + DESCRIPTOR_HEADERS:
        if not os.path.isfile(p):
            raise EvalError(f"missing source file: {p}")
    comp = compiler_version(cxx)
    key = hashlib.sha256((comp + "\n" + "\n".join(_sha256_file(p) for p in DESCRIPTOR_SOURCES + DESCRIPTOR_HEADERS)).encode()).hexdigest()[:16]
    os.makedirs(build_dir, exist_ok=True)
    so = os.path.join(build_dir, f"libsld-{key}.so")
    if not os.path.isfile(so):
        tmp = so + f".tmp{os.getpid()}"
        cmd = [cxx, "-O2", "-std=c++17", "-fPIC", "-shared", "-I", SRC] + DESCRIPTOR_SOURCES + ["-o", tmp]
        r = subprocess.run(cmd, capture_output=True, text=True)
        if r.returncode != 0:
            raise EvalError("compiling the shipped descriptor failed:\n" + r.stderr)
        os.replace(tmp, so)
    return so, comp


class Shipped:
    """ctypes bindings to the shipped computeDescriptor and Index (as Fable's common.py)."""

    def __init__(self, so_path):
        L = ctypes.CDLL(so_path)
        fp = ctypes.POINTER(ctypes.c_float)
        L.sld_dims.restype = ctypes.c_int
        L.sld_desc.argtypes = [fp, ctypes.c_longlong, ctypes.c_double, fp]
        L.sld_index_new.restype = ctypes.c_void_p
        L.sld_index_free.argtypes = [ctypes.c_void_p]
        L.sld_index_add.argtypes = [ctypes.c_void_p, ctypes.c_longlong, fp]
        L.sld_index_finalise.argtypes = [ctypes.c_void_p]
        L.sld_index_query.argtypes = [ctypes.c_void_p, fp, ctypes.c_int, ctypes.c_float, ctypes.c_float, ctypes.c_float,
                                      ctypes.c_longlong, ctypes.POINTER(ctypes.c_longlong), fp]
        L.sld_index_query.restype = ctypes.c_int
        if L.sld_dims() != DIMS:
            raise EvalError(f"descriptor has {L.sld_dims()} dimensions, expected {DIMS}")
        self.L = L

    def desc(self, mono, rate):
        m = np.ascontiguousarray(mono, dtype=np.float32)
        out = (ctypes.c_float * DIMS)()
        self.L.sld_desc(m.ctypes.data_as(ctypes.POINTER(ctypes.c_float)), len(m), float(rate), out)
        return np.array(out, dtype=np.float32)


class Index:
    def __init__(self, shipped, vectors):
        self.L = shipped.L
        self.p = self.L.sld_index_new()
        self.n = len(vectors)
        for i, v in enumerate(vectors):
            v = np.ascontiguousarray(v, dtype=np.float32)
            self.L.sld_index_add(self.p, i, v.ctypes.data_as(ctypes.POINTER(ctypes.c_float)))
        self.L.sld_index_finalise(self.p)

    def __del__(self):
        if getattr(self, "p", None):
            self.L.sld_index_free(self.p)
            self.p = None

    def query(self, q, k, w=(1, 1, 1), exclude=-1):
        q = np.ascontiguousarray(q, dtype=np.float32)
        keys = (ctypes.c_longlong * k)()
        dist = (ctypes.c_float * k)()
        n = self.L.sld_index_query(self.p, q.ctypes.data_as(ctypes.POINTER(ctypes.c_float)), k, float(w[0]), float(w[1]),
                                   float(w[2]), exclude, keys, dist)
        return list(keys[:n]), list(dist[:n])


# ---------------------------------------------------------------- corpus
def load_mono(source):
    """Same preparation as the worker's opDescriptor (Fable common.py): first 30 s, first 8 channels averaged.
    source: a path or a file-like object (load_verified passes the verified bytes)."""
    import soundfile as sf
    x, rate = sf.read(source, dtype="float32", always_2d=True)
    x = x[: int(round(rate * 30.0)), :8]
    return np.ascontiguousarray(x.mean(axis=1), dtype=np.float32), float(rate)


def read_verified(corpus, entry):
    """Read one corpus file and check its SHA-256 against the file list. Returns the verified bytes."""
    path = os.path.join(corpus, *entry["rel"].split("/"))
    if not os.path.isfile(path):
        raise EvalError(f"missing corpus file: {entry['rel']}")
    with open(path, "rb") as f:
        data = f.read()
    got = hashlib.sha256(data).hexdigest()
    if got != entry["sha256"]:
        raise EvalError(f"hash mismatch for {entry['rel']}: expected {entry['sha256']}, got {got}")
    return data


def load_verified(corpus, entry):
    """Decode audio from exactly the bytes whose hash was checked, never from a second read of the path. Every pass
    that needs audio calls this, so a file replaced during a run is caught as a hash mismatch."""
    import io
    return load_mono(io.BytesIO(read_verified(corpus, entry)))


def filelist_digest(raw):
    """SHA-256 of the file list with CRLF line ends normalised to LF, so a Windows checkout that converts line ends
    gives the same binding as the committed (LF) file. For an LF file this is the plain SHA-256 of its bytes."""
    return hashlib.sha256(raw.replace(b"\r\n", b"\n")).hexdigest()


def load_filelist(path):
    if not os.path.isfile(path):
        raise EvalError(f"missing file list: {path}")
    with open(path, "rb") as f:
        raw = f.read()
    try:
        doc = json.loads(raw)
        files = doc["files"]
        for e in files:
            if not (isinstance(e.get("rel"), str) and re.fullmatch(r"[0-9a-f]{64}", e.get("sha256", ""))):
                raise ValueError(f"bad entry {e!r}")
    except (ValueError, KeyError, TypeError) as e:
        raise EvalError(f"malformed file list {path}: {e}")
    return doc, filelist_digest(raw)


def check_corpus_commit(corpus, expected):
    """A git checkout must be at the pinned commit; per-file hashes are verified in any case."""
    if not os.path.isdir(corpus):
        raise EvalError(f"corpus directory not found: {corpus}")
    if not expected or not os.path.exists(os.path.join(corpus, ".git")):
        return
    r = subprocess.run(["git", "-C", corpus, "rev-parse", "HEAD"], capture_output=True, text=True)
    if r.returncode != 0:
        raise EvalError(f"cannot read corpus commit: {r.stderr.strip()}")
    if r.stdout.strip() != expected:
        raise EvalError(f"corpus is at {r.stdout.strip()}, expected {expected}")


# ---------------------------------------------------------------- labels (Fable common.py, verbatim regexes)
RR = re.compile(r"(?i)(?:^|[_\- ])rr(\d+)(?=[_\- .]|$)")
VEL = re.compile(r"(?i)(?:^|[_\- ])(?:vl|v)(\d+)(?=[_\- .]|$)")


def labels(rel):
    parts = rel.split("/")
    name = os.path.splitext(parts[-1])[0]
    folder = "/".join(parts[:-1])
    rr = RR.search(name)
    return dict(inst="/".join(parts[:3]), folder=folder, family=parts[0], rr=int(rr.group(1)) if rr else None,
                stem_rr=folder + "/" + RR.sub("", name))


# ---------------------------------------------------------------- methods
class Method:
    """descriptor v1 + input preparation + post-processing + weights."""

    def __init__(self, name, prepare=None, post=None, weights=(1.0, 1.0, 1.0), post_indexed=None):
        self.name, self.prepare, self.post, self.weights = name, prepare, post, tuple(float(w) for w in weights)
        self.post_indexed = post_indexed     # built-in only: post that also sees the file's position in the list

    def vector(self, shipped, x, rate, file_index):
        if self.prepare is not None:
            x, rate = self.prepare(np.asarray(x, dtype=np.float32), float(rate))
            x = np.ascontiguousarray(x, dtype=np.float32)
            if x.ndim != 1:
                raise EvalError(f"{self.name}: prepare() must return a 1-D array")
            if not np.isfinite(x).all() or not np.isfinite(rate) or rate <= 0:
                raise EvalError(f"{self.name}: prepare() returned non-finite samples or an invalid rate")
        v = shipped.desc(x, rate)
        if self.post is not None:
            v = np.asarray(self.post(v.copy()), dtype=np.float32)
        if self.post_indexed is not None:
            v = self.post_indexed(v.copy(), file_index)
        if v.shape != (DIMS,) or not np.isfinite(v).all():
            raise EvalError(f"{self.name}: descriptor must be {DIMS} finite floats")
        return v


def _d3_post(v, file_index):
    perm = list(TIMBRE)
    random.Random(D3_SEED * 1_000_003 + file_index).shuffle(perm)
    out = v.copy()
    out[TIMBRE] = v[perm]
    return out


BUILTIN = {
    "v1": lambda: Method("v1"),
    "D1": lambda: Method("D1", weights=(0, 1, 0)),                 # envelope aspect only
    "D2": lambda: Method("D2", weights=(0, 0, 1)),                 # "pitch" aspect only
    "D3": lambda: Method("D3", post_indexed=_d3_post),             # timbre dims shuffled per file, fixed seed
}


def load_method(spec):
    if spec in BUILTIN:
        return BUILTIN[spec]()
    if not spec.endswith(".py"):
        raise EvalError(f"unknown method {spec!r}: use one of {sorted(BUILTIN)} or a path to a .py plugin")
    if not os.path.isfile(spec):
        raise EvalError(f"method plugin not found: {spec}")
    name = "plugin:" + os.path.splitext(os.path.basename(spec))[0]
    try:
        modspec = importlib.util.spec_from_file_location("sld_eval_plugin", spec)
        mod = importlib.util.module_from_spec(modspec)
        modspec.loader.exec_module(mod)
    except Exception as e:     # noqa: BLE001 - any plugin failure stops the run
        raise EvalError(f"cannot load plugin {spec}: {e!r}")
    prepare, post = getattr(mod, "prepare", None), getattr(mod, "post", None)
    weights = getattr(mod, "weights", (1, 1, 1))
    if prepare is None and post is None and not hasattr(mod, "weights"):
        raise EvalError(f"plugin {spec} defines none of prepare, post, weights")
    for f, n in ((prepare, "prepare"), (post, "post")):
        if f is not None and not callable(f):
            raise EvalError(f"plugin {spec}: {n} is not callable")
    try:
        weights = tuple(float(w) for w in weights)
    except (TypeError, ValueError):
        raise EvalError(f"plugin {spec}: weights must be three numbers")
    if len(weights) != 3 or not all(np.isfinite(weights)) or min(weights) < 0 or sum(weights) <= 0:
        raise EvalError(f"plugin {spec}: weights must be three finite non-negative numbers, not all 0")
    return Method(name, prepare, post, weights)


# ---------------------------------------------------------------- invariance transforms (exp1: transforms(), verbatim)
def transforms(x, rate):
    from scipy.signal import resample_poly
    y = {}
    y["gain -12 dB"] = (x * 10 ** (-12 / 20), rate)
    y["polarity inverted"] = (-x, rate)
    y["25 ms leading silence"] = (np.concatenate([np.zeros(int(0.025 * rate), np.float32), x]), rate)
    y["200 ms leading silence"] = (np.concatenate([np.zeros(int(0.2 * rate), np.float32), x]), rate)
    y["1 s trailing silence"] = (np.concatenate([x, np.zeros(int(rate), np.float32)]), rate)
    to = 48000 if int(rate) == 44100 else 44100
    y[f"resampled {int(rate)}->{to}"] = (resample_poly(x.astype(np.float64), to // 300, int(rate) // 300).astype(np.float32), float(to)) if int(rate) in (44100, 48000) else None
    y["resampled x2 (e.g. 44.1k->88.2k)"] = (resample_poly(x.astype(np.float64), 2, 1).astype(np.float32), rate * 2)
    q = np.round(x * 32767) / 32767
    y["16-bit requantised"] = (q.astype(np.float32), rate)
    return y


# ---------------------------------------------------------------- statistics
def cluster_bootstrap(clusters, seed=BOOT_SEED, n_boot=BOOT_N):
    """Pack-level (instrument) bootstrap 95% interval of a pooled rate. clusters: {cluster: (hits, n)}."""
    keys = sorted(clusters)
    if not keys:
        return [0.0, 0.0]
    hits = np.array([clusters[k][0] for k in keys], dtype=np.float64)
    ns = np.array([clusters[k][1] for k in keys], dtype=np.float64)
    rng = np.random.default_rng(seed)
    idx = rng.integers(0, len(keys), size=(n_boot, len(keys)))
    h, n = hits[idx].sum(axis=1), ns[idx].sum(axis=1)
    rates = np.where(n > 0, h / np.maximum(n, 1), 0.0)
    return [float(np.percentile(rates, 2.5)), float(np.percentile(rates, 97.5))]


def clusters_of(items):
    """items: iterable of (cluster, value in [0, 1]) -> {cluster: (sum, n)}"""
    c = collections.defaultdict(lambda: [0.0, 0])
    for k, v in items:
        c[k][0] += float(v)
        c[k][1] += 1
    return {k: (a, b) for k, (a, b) in c.items()}


def rounded(o):
    if isinstance(o, float):
        r = round(o, 6)
        return 0.0 if r == 0 else r
    if isinstance(o, dict):
        return {k: rounded(v) for k, v in o.items()}
    if isinstance(o, (list, tuple)):
        return [rounded(v) for v in o]
    if isinstance(o, (np.floating,)):
        return rounded(float(o))
    if isinstance(o, (np.integer,)):
        return int(o)
    return o


def dumps(doc):
    return json.dumps(rounded(doc), sort_keys=True, indent=1, ensure_ascii=False, allow_nan=False) + "\n"
