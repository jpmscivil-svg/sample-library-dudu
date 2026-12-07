# L0b WP7 / T-L11: checks an sld_bench JSON against the N01 §10 budgets and the owner budget (UI 800 MB, audition cache
# 256 MB, workers 512 MB each). Synthetic library on a CI runner; real-PC figures are P-1a. L-P5 is reported, not gated
# (N01 marks it unproven).
#
# WO-L2 (BenchGates): ALL 31 gates are evaluated on every input. A field a gate reads that is missing, null, of the wrong
# JSON type (Appendix G v1.4), or a non-finite token (NaN, Infinity, -Infinity) is a FAIL of that gate, naming the field
# and the reason - never a skip and never a traceback. Output contract:
#   one line per gate, all 31: "PASS  <gate>: <value> (limit <limit>)" or "FAIL  <gate>: <field reasons> (limit <limit>)"
#   then "N of 31 evaluated, F failed"; exit 0 only if N = 31 and F = 0, else 1.
# A file that cannot be used at all (unreadable, empty, invalid JSON, top level not an object) gives one line
# "INPUT REJECTED: <reason>", 31 FAIL lines with reason "input rejected", "31 of 31 evaluated, 31 failed", exit 1.
# INFO lines are reports, not gates: they never change a gate line, the summary or the exit code.
# Every printed line is one line: a line break or other control character taken from the input (a string value, a
# reason) is printed escaped as \uXXXX, so input text can never add or forge a line.
import decimal, fractions, json, math, re, sys

GATES = 31


class Bad:
    """A non-finite token (NaN, Infinity, -Infinity) read from the JSON: kept in its field and reported there."""
    def __init__(self, token): self.token = token
    def __repr__(self): return self.token


class BigInt(decimal.Decimal):
    """An integer literal too long for Python's int/str conversion limit: kept exact (a Decimal), still type I and N."""


def parse_int(token):
    try:
        return int(token)                                  # within the interpreter's int/str digit limit (any setting)
    except ValueError:
        return BigInt(token)


def is_int(v): return (isinstance(v, int) and not isinstance(v, bool)) or isinstance(v, BigInt)


MISSING = object()


def kind(v):
    if v is MISSING: return "missing"
    if v is None: return "null"
    if isinstance(v, Bad): return "non-finite " + v.token
    if isinstance(v, bool): return "boolean"
    if is_int(v): return "integer"
    if isinstance(v, float): return "number" if math.isfinite(v) else "non-finite " + repr(v)
    if isinstance(v, str): return "string"
    if isinstance(v, list): return "array"
    if isinstance(v, dict): return "object"
    return type(v).__name__


# type checks (Appendix G v1.4): each returns None when the value is valid, else the reason
def type_reason(v, t):
    if v is MISSING: return "missing"
    if v is None: return "null"
    if isinstance(v, Bad): return "non-finite value " + v.token
    if t == "N":
        if not (is_int(v) or isinstance(v, float)): return "wrong type: " + kind(v) + " (expected a number)"
        if isinstance(v, float) and not math.isfinite(v): return "non-finite value " + repr(v)   # e.g. 1e999 (an int is always finite)
        return None
    if t == "I":
        if not is_int(v): return "wrong type: " + kind(v) + " (expected an integer)"
        return None
    if t == "B":
        return None if isinstance(v, bool) else "wrong type: " + kind(v) + " (expected true or false)"
    if t == "S":
        return None if isinstance(v, str) else "wrong type: " + kind(v) + " (expected a string)"
    raise ValueError(t)


def exact(v):
    """A valid N/I value as an exact rational (floats and long integers convert exactly)."""
    return fractions.Fraction(v) if not isinstance(v, BigInt) else fractions.Fraction(decimal.Decimal(v))


def wal_ok(v, per, files):
    """WO-L2 gates 9, 10: v <= 25% of (per * files), decided exactly - never through a float product that can
    overflow to infinity or become NaN (0 x a huge integer). BenchGates decides it the same way (BigInteger)."""
    return exact(v) <= exact(per) * exact(files) / 4


def wal_shown(per, files):
    """The limit as shown before WO-L2 (the float product, truncated); beyond the float range, its magnitude."""
    try:
        q = float(per) * float(files) * 0.25
        if math.isfinite(q): return str(int(q))
    except OverflowError:
        pass
    x = exact(per) * exact(files) / 4
    if x == 0: return "0"
    k = math.floor(math.log10(abs(x.numerator)) - math.log10(x.denominator))
    return ("-" if x < 0 else "") + f"~1e+{k}"


_CTRL = re.compile("[\x00-\x1f\x7f-\x9f\u2028\u2029]")


def one_line(s):
    """Escapes every character that could end or split a printed line."""
    return _CTRL.sub(lambda m: "\\u%04x" % ord(m.group()), s)


class Ctx:
    """Field access for one gate: every problem is collected as (field, reason); values come back as None if invalid."""
    def __init__(self, b): self.b, self.problems = b, []

    def get(self, key, t):
        v = self.b.get(key, MISSING)
        r = type_reason(v, t)
        if r: self.problems.append((key, r)); return None
        return v

    def dist(self, key, need_n=True):
        """A p95/n object (type D): both p95 (number) and n (integer) must be present and valid."""
        v = self.b.get(key, MISSING)
        if not isinstance(v, dict) or isinstance(v, bool):
            r = type_reason(v, "N") if v is MISSING or v is None or isinstance(v, Bad) else "wrong type: " + kind(v) + " (expected an object with p95 and n)"
            self.problems.append((key, r)); return None, None
        p95, n = v.get("p95", MISSING), v.get("n", MISSING)
        rp, rn = type_reason(p95, "N"), type_reason(n, "I")
        if rp: self.problems.append((key + ".p95", rp))
        if rn: self.problems.append((key + ".n", rn))
        return (None if rp else p95), (None if rn else n)

    def limit(self, field, ok, why):
        """A threshold: recorded as that field's FAIL when the (valid) value breaks it."""
        if not ok: self.problems.append((field, why))

    @property
    def valid(self): return not self.problems


def gates_of(b):
    """Yields (label, limit, fn); fn(ctx) returns the value shown on the PASS line (problems are collected in ctx)."""
    def g1(c):
        ident, files, done = c.get("scan_identified", "I"), c.get("corpus_files", "I"), c.get("scan_completed", "B")
        if c.valid:
            c.limit("scan_completed", done is True, "not true")
            c.limit("scan_identified", ident == files, f"{ident} != corpus_files {files}")
        return ident
    def g2(c):
        vals = [c.get(k, "S") for k in ("add_Src", "add_Src2", "add_Src3")]
        if c.valid:
            for k, v in zip(("add_Src", "add_Src2", "add_Src3"), vals): c.limit(k, v == "ok", f"{v!r} is not 'ok'")
        return vals
    def num(key, op, lim):
        def f(c):
            v = c.get(key, "N")
            if c.valid: c.limit(key, op(v, lim), f"{v} breaks the limit")
            return v
        return f
    def dist(key, p95_lim, n_min=None):
        def f(c):
            p95, n = c.dist(key)
            if c.valid:
                c.limit(key + ".p95", p95 <= p95_lim, f"{p95} > {p95_lim}")
                if n_min is not None: c.limit(key + ".n", n >= n_min, f"{n} < {n_min}")
            return p95
        return f
    le, lt = (lambda v, l: v <= l), (lambda v, l: v < l)

    def idx_limit():
        per, files = b.get("LP7_index_bytes_per_file", MISSING), b.get("indexed_files", MISSING)
        if type_reason(per, "N") or type_reason(files, "N"): return "<= 25% of index"
        return f"<= 25% of index ({wal_shown(per, files)})"
    def wal(key):
        def f(c):
            v, per, files = c.get(key, "N"), c.get("LP7_index_bytes_per_file", "N"), c.get("indexed_files", "N")
            if c.valid: c.limit(key, wal_ok(v, per, files), f"{v} > 25% of index ({wal_shown(per, files)})")
            return v
        return f
    def g12(c):
        budget, used = c.get("audition_cache_budget", "I"), c.get("audition_cache_bytes", "I")
        if c.valid:
            c.limit("audition_cache_budget", budget == 256 << 20, f"{budget} != {256 << 20}")
            c.limit("audition_cache_bytes", used <= budget, f"{used} > audition_cache_budget {budget}")
        return budget
    def g13(c):
        v = c.get("worker_peak_mb", "N")
        if c.valid: c.limit("worker_peak_mb", 0 < v <= 512, f"{v} is not in (0, 512]")
        return v
    def g14(c):
        v = c.get("worker_cap", "I")
        if c.valid: c.limit("worker_cap", v == 2, f"{v} != 2")
        return v
    def true(key):
        def f(c):
            v = c.get(key, "B")
            if c.valid: c.limit(key, v is True, "not true")
            return v
        return f
    def g20(c):
        keys = ("describe_analysed", "descriptors_stored", "describe_failed", "describe_remaining")
        a, s, fl, r = (c.get(k, "I") for k in keys)
        e = c.get("describe_errors", "S")
        if c.valid:
            c.limit("describe_analysed", a > 0, f"{a} is not > 0")
            c.limit("descriptors_stored", a == s, f"{s} != describe_analysed {a}")
            c.limit("describe_failed", fl == 0, f"{fl} != 0")
            c.limit("describe_remaining", r == 0, f"{r} != 0")
            c.limit("describe_errors", e == "none", f"{e!r} is not 'none'")
        return (a, s, fl, r, e)
    def zeros(*keys, expect=None):
        def f(c):
            vals = [c.get(k, "I") for k in keys]
            if c.valid:
                for k, v, want in zip(keys, vals, expect or [0] * len(keys)): c.limit(k, v == want, f"{v} != {want}")
            return tuple(vals)
        return f
    def g23(c):
        v = c.get("organise_tagged", "I")
        if c.valid: c.limit("organise_tagged", v >= 50000, f"{v} < 50000")
        return v
    def g27(c):
        a, o = c.get("LP2_async_rapid_newest_delivered", "B"), c.get("LP2_async_rapid_in_order", "B")
        if c.valid:
            c.limit("LP2_async_rapid_newest_delivered", a is True, "not true")
            c.limit("LP2_async_rapid_in_order", o is True, "not true")
        return (a, o)

    return [
        ("corpus indexed", lambda: f"== {b['corpus_files']}" if type_reason(b.get("corpus_files", MISSING), "I") is None else "== corpus_files", g1),
        ("sources registered", "all ok", g2),
        ("L-P1 start, warm (ms)", "<= 2000", num("LP1_start_warm_ms", le, 2000)),
        ("L-P2 filter p95 idle (ms)", "<= 100", dist("LP2_filter_idle_ms", 100, 100)),
        ("L-P2 filter p95 while indexing (ms)", "<= 200", dist("LP2_filter_while_indexing_ms", 200, 100)),
        ("L-P4 audition prefetched p95 (ms)", "<= 30", dist("LP4_audition_prefetched_ms", 30)),
        ("L-P4 audition not-yet-decoded p95, OS cache warm (ms)", "<= 80 over >= 20 files", dist("LP4_audition_cold_ms", 80, 20)),
        ("L-P7 index bytes per file", "<= 1536", num("LP7_index_bytes_per_file", le, 1536)),
        ("L-P7 WAL+SHM after indexing (bytes)", idx_limit, wal("LP7_wal_shm_bytes")),
        ("L-P7 WAL+SHM peak while indexing (bytes)", idx_limit, wal("LP7_wal_shm_peak_while_indexing_bytes")),
        ("L-P8 UI process (MB)", "<= 800", num("LP8_ui_peak_rss_mb", le, 800)),
        ("audition cache budget (bytes)", "== 256 MB", g12),
        ("worker peak (MB, every worker of the run incl. large files)", "<= 512", g13),
        ("worker cap", "== 2", g14),
        ("L-P12 cancel takes effect (a running scan stops)", "true", true("LP12_cancel_was_running")),
        ("L-P12 shutdown (ms)", "< 2000", num("LP12_shutdown_ms", lt, 2000)),
        ("L-P13 idle CPU (%)", "< 1", num("LP13_idle_cpu_percent", lt, 1)),
        # L0c/L0d (D5): evaluated on every input (WO-L2: a missing similarity section fails these gates, it is never skipped)
        ("L-P3 similarity p95 (ms, real descriptors, global + family)", "<= 150 over >= 100", dist("LP3_similar_ms", 150, 100)),
        ("L-P7 vector bytes per audio (stored pages per descriptor)", "<= 256", num("LP7_vector_bytes_per_audio", le, 256)),
        # B3-16: the figures above must come from real work - every file analysed, every query answered with k hits
        ("similarity analysis complete", "analysed == stored > 0, 0 failed, 0 remaining, no error (B4-08)", g20),
        ("similarity queries answered", "0 errors, 0 short", zeros("similar_errors", "similar_short_results")),
        ("L-P3 cold similarity query incl. index rebuild (ms)", "<= 2000", num("LP3_similar_cold_ms", le, 2000)),
        ("50k items tagged for the rule queries", ">= 50000", g23),
        ("L-P2 rule query p95 with 50k tagged, same view again (ms)", "<= 100", dist("LP2_rule_query_50k_tagged_ms", 100, 100)),
        # SLD-G2a (N25): the shell shows the first page at once and counts in the background - the response is the first page
        ("L-P2 first page, cold (first after a user-data change), count in the background: p95 (ms)", "<= 100", dist("LP2_async_first_page_cold_ms", 100, 8)),
        ("background counts exact and correct (cold views)", "8 exact, 0 wrong", zeros("LP2_async_count_exact", "LP2_async_count_wrong", expect=[8, 0])),
        ("rapid view changes: newest count delivered, never an older one after it", "true, true", g27),
        ("L-P2 page p95 during rapid view changes (ms)", "<= 100", dist("LP2_async_rapid_page_ms", 100)),
        ("L-P2 page p95 while editing + indexing with counts running (ms)", "<= 200", dist("LP2_async_busy_page_ms", 200, 10)),
        ("count exact and correct once the data is still", "true", true("LP2_async_after_busy_exact_correct")),
        ("L-P8 UI process peak incl. the background count (MB)", "<= 800", num("LP8_ui_peak_rss_after_async_mb", le, 800)),
    ]


# INFO lines (not gates), placed after the gate they followed before WO-L2; each is computed defensively (never raises)
def infos(b):
    def get(k): return b.get(k)
    def rule_cold():
        v = b.get("LP2_rule_query_cold_ms")
        return v["max"] if isinstance(v, dict) and "max" in v else v
    after = {
        6: [("L-P4 audition first after start, incl. worker start (ms)", lambda: get("LP4_first_audition_after_start_ms"))],
        7: [("L-P5 small files (files/s)", lambda: get("LP5_files_per_s")),
            ("L-P5 large files (files/s, MB/s, MB)", lambda: (get("LP5_large_files_per_s"), get("LP5_large_mb_per_s"), get("LP5_large_mb")))],
        13: [("reaped children ru_maxrss (MB, POSIX; NOT worker memory: Linux keeps the fork-time high-water mark across exec, so it includes the parent pages shared at fork)",
              lambda: get("worker_peak_rss_mb"), "worker_peak_rss_mb")],
        15: [("L-P12 cancel signalled (ms; an atomic flag)", lambda: get("LP12_cancel_signalled_ms")),
             ("L-P12 cancel quiescent (ms; N01: reported separately)", lambda: get("LP12_cancel_quiescent_ms"))],
        24: [("L-P2 rule query, first after a user-data change (cold; max of 4 rules, ms) - NOT gated, disclosed", rule_cold)],
        31: [("pages measured while the source was being indexed", lambda: get("LP2_async_busy_pages_while_indexing")),
             ("background count completion, cold views (ms) - reported (the page does not wait for it)", lambda: get("LP2_async_count_completion_cold_ms")),
             ("counts delivered while editing + indexing: exact / labelled stale", lambda: (get("LP2_async_busy_exact"), get("LP2_async_busy_stale"))),
             ("similarity analysis rate (files/s)", lambda: get("describe_per_s")),
             ("facts upgrade rate (rows/s)", lambda: get("facts_upgrade_per_s")),
             ("scale", lambda: get("scale_note")),
             ("L-P8 note", lambda: "headless session (no UI table); the shell's own figure is P-1a")],
    }
    out = {}
    for i, items in after.items():
        lines = []
        for item in items:
            try:
                if len(item) == 3 and item[2] not in b: continue          # optional: reported only when present
                lines.append(f"INFO  {item[0]}: {item[1]()}")
            except Exception:                                            # an INFO input can never break the check
                lines.append(f"INFO  {item[0]}: (unavailable)")
        out[i] = lines
    return out


_WS = re.compile(r"[ \t\n\r]*")
_NUM = re.compile(r"(-?(?:0|[1-9]\d*))(\.\d+)?([eE][-+]?\d+)?")


def _ws(s, pos): return _WS.match(s, pos).end()


def _key(s, pos):
    if not s.startswith('"', pos): raise ValueError(f"expected a key at char {pos}")
    k, pos = json.decoder.scanstring(s, pos + 1, True)
    pos = _ws(s, pos)
    if not s.startswith(":", pos): raise ValueError(f"expected ':' at char {pos}")
    return k, _ws(s, pos + 1)


def _scalar(s, pos):
    if s.startswith('"', pos): return json.decoder.scanstring(s, pos + 1, True)
    for tok, val in (("null", None), ("true", True), ("false", False)):
        if s.startswith(tok, pos): return val, pos + len(tok)
    m = _NUM.match(s, pos)
    if m:
        i, frac, exp = m.groups()
        return (float(i + (frac or "") + (exp or "")) if frac or exp else parse_int(i)), m.end()
    for tok in ("NaN", "Infinity", "-Infinity"):
        if s.startswith(tok, pos): return Bad(tok), pos + len(tok)
    raise ValueError(f"unexpected character at char {pos}")


def loads_deep(s):
    """json.loads semantics (with Bad and parse_int) without recursion, so nesting depth never rejects a file: used
    when json.loads reaches the recursion limit. A deeply nested INFO-only value can not change a gate (rule 1(iv))."""
    stack, pos = [], _ws(s, 0)
    while True:
        if pos >= len(s): raise ValueError(f"unexpected end at char {pos}")
        c = s[pos]
        if c == "{":
            pos = _ws(s, pos + 1)
            if s.startswith("}", pos): v, pos = {}, pos + 1
            else:
                k, pos = _key(s, pos); stack.append([{}, k]); continue
        elif c == "[":
            pos = _ws(s, pos + 1)
            if s.startswith("]", pos): v, pos = [], pos + 1
            else:
                stack.append([[], None]); continue
        else:
            v, pos = _scalar(s, pos)
        while True:                                         # hand the finished value to its container
            if not stack:
                end = _ws(s, pos)
                if end != len(s): raise ValueError(f"Extra data at char {end}")
                return v
            top = stack[-1]
            if isinstance(top[0], dict): top[0][top[1]] = v       # a repeated key: the last one counts (as json.loads)
            else: top[0].append(v)
            pos = _ws(s, pos)
            if s.startswith(",", pos):
                pos = _ws(s, pos + 1)
                if isinstance(top[0], dict): top[1], pos = _key(s, pos)
                break
            if s.startswith("}" if isinstance(top[0], dict) else "]", pos):
                pos += 1; v = stack.pop()[0]; continue
            raise ValueError(f"expected ',' or a closing bracket at char {pos}")


def load(argv):
    """Returns (dict, None) or (None, reason)."""
    if len(argv) < 2: return None, "no bench JSON file given"
    try:
        with open(argv[1], "rb") as f: raw = f.read()
    except OSError as e:
        return None, f"cannot read the file ({e.strerror or e})"
    if not raw.strip(): return None, "empty file"
    try:
        text = raw.decode("utf-8-sig")
    except UnicodeDecodeError:
        return None, "not UTF-8 text"
    try:
        try:
            b = json.loads(text, parse_constant=Bad, parse_int=parse_int)
        except RecursionError:                              # deeper than the interpreter's recursion limit: same rules, no recursion
            b = loads_deep(text)
    except (ValueError, RecursionError) as e:
        return None, f"invalid JSON ({str(e)[:120]})"
    if not isinstance(b, dict): return None, f"the top level is {kind(b)}, not an object"
    return b, None


def main(argv):
    try: sys.stdout.reconfigure(errors="backslashreplace")   # odd text in a field never stops the output (Windows consoles)
    except Exception: pass
    b, why = load(argv)
    rows, evaluated, failed = [], 0, 0
    if b is None:
        rows.append(f"INPUT REJECTED: {why}")
        for label, limit, _ in gates_of({}):
            rows.append(f"FAIL  {label}: input rejected (limit {limit() if callable(limit) else limit})")
            evaluated += 1; failed += 1
    else:
        info = infos(b)
        for i, (label, limit, fn) in enumerate(gates_of(b), start=1):
            c = Ctx(b)
            try:
                value = fn(c)
            except Exception as e:                                       # defensive: a gate never aborts the check
                c.problems.append(("(gate)", f"internal error {type(e).__name__}"))
                value = None
            try: lim = limit() if callable(limit) else limit
            except Exception: lim = "?"
            if c.problems:
                rows.append(f"FAIL  {label}: " + "; ".join(f"field {k}: {r}" for k, r in c.problems) + f" (limit {lim})")
                failed += 1
            else:
                rows.append(f"PASS  {label}: {value} (limit {lim})")
            evaluated += 1
            rows.extend(info.get(i, []))
    rows.append(f"{evaluated} of {GATES} evaluated, {failed} failed")
    print("\n".join(one_line(r) for r in rows))
    sys.stdout.flush()
    return 0 if evaluated == GATES and failed == 0 else 1


if __name__ == "__main__":
    try:
        code = main(sys.argv)
    except BaseException as e:                                           # last resort: still the contract's exit code
        try: print(f"check_budgets: unexpected error {type(e).__name__}", file=sys.stderr)
        except Exception: pass
        code = 1
    sys.exit(code)
