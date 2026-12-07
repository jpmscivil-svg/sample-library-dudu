# WO-L2 (BenchGates): the fixture matrix for the benchmark gate checkers (check_budgets.py and BenchGates in
# P1a-Check.ps1). Each fixture is a bench JSON text plus the expected outcome of every one of the 31 gates.
#   python fixtures.py --emit DIR    writes DIR/<id>.json and DIR/manifest.tsv (id, expected FAIL gates, fields, summary)
# Used by test_check_budgets.py (Python checker) and Test-BenchGates.ps1 (PowerShell checker), so both are judged on
# the same inputs. Field table: WO-L2 Appendix G v1.4.
import copy, json, os, sys

HERE = os.path.dirname(os.path.abspath(__file__))
GOOD = os.path.join(HERE, "good-34b2d13.json")       # the observer's reference bench JSON of main 34b2d13 (C-L2-1)

# gate number -> [(field, type)]; D = p95/n object (both subfields read and checked)
GATES = {
    1: [("scan_identified", "I"), ("corpus_files", "I"), ("scan_completed", "B")],
    2: [("add_Src", "S"), ("add_Src2", "S"), ("add_Src3", "S")],
    3: [("LP1_start_warm_ms", "N")],
    4: [("LP2_filter_idle_ms", "D")],
    5: [("LP2_filter_while_indexing_ms", "D")],
    6: [("LP4_audition_prefetched_ms", "D")],
    7: [("LP4_audition_cold_ms", "D")],
    8: [("LP7_index_bytes_per_file", "N")],
    9: [("LP7_wal_shm_bytes", "N"), ("LP7_index_bytes_per_file", "N"), ("indexed_files", "N")],
    10: [("LP7_wal_shm_peak_while_indexing_bytes", "N"), ("LP7_index_bytes_per_file", "N"), ("indexed_files", "N")],
    11: [("LP8_ui_peak_rss_mb", "N")],
    12: [("audition_cache_budget", "I"), ("audition_cache_bytes", "I")],
    13: [("worker_peak_mb", "N")],
    14: [("worker_cap", "I")],
    15: [("LP12_cancel_was_running", "B")],
    16: [("LP12_shutdown_ms", "N")],
    17: [("LP13_idle_cpu_percent", "N")],
    18: [("LP3_similar_ms", "D")],
    19: [("LP7_vector_bytes_per_audio", "N")],
    20: [("describe_analysed", "I"), ("descriptors_stored", "I"), ("describe_failed", "I"), ("describe_remaining", "I"), ("describe_errors", "S")],
    21: [("similar_errors", "I"), ("similar_short_results", "I")],
    22: [("LP3_similar_cold_ms", "N")],
    23: [("organise_tagged", "I")],
    24: [("LP2_rule_query_50k_tagged_ms", "D")],
    25: [("LP2_async_first_page_cold_ms", "D")],
    26: [("LP2_async_count_exact", "I"), ("LP2_async_count_wrong", "I")],
    27: [("LP2_async_rapid_newest_delivered", "B"), ("LP2_async_rapid_in_order", "B")],
    28: [("LP2_async_rapid_page_ms", "D")],
    29: [("LP2_async_busy_page_ms", "D")],
    30: [("LP2_async_after_busy_exact_correct", "B")],
    31: [("LP8_ui_peak_rss_after_async_mb", "N")],
}
INFO_FIELDS = ["LP4_first_audition_after_start_ms", "LP5_files_per_s", "LP5_large_files_per_s", "LP5_large_mb_per_s", "LP5_large_mb",
               "worker_peak_rss_mb", "LP12_cancel_signalled_ms", "LP12_cancel_quiescent_ms", "LP2_rule_query_cold_ms",
               "LP2_async_busy_pages_while_indexing", "LP2_async_count_completion_cold_ms", "LP2_async_busy_exact", "LP2_async_busy_stale",
               "describe_per_s", "facts_upgrade_per_s", "scale_note"]
LP5_GROUP = ["LP5_large_files_per_s", "LP5_large_mb_per_s", "LP5_large_mb"]

NAN, INF, NINF = float("nan"), float("inf"), float("-inf")
DROP = object()
# the pre-registered malformed set per type (WO-L2 §2A): missing; null; every wrong JSON type; NaN, Infinity, -Infinity
BAD = {
    "N": [("missing", DROP), ("null", None), ("string", "1"), ("true", True), ("false", False), ("array", [1]), ("object", {"v": 1}), ("NaN", NAN), ("Inf", INF), ("-Inf", NINF)],
    "I": [("missing", DROP), ("null", None), ("string", "1"), ("true", True), ("false", False), ("array", [1]), ("object", {"v": 1}), ("NaN", NAN), ("Inf", INF), ("-Inf", NINF)],
    "B": [("missing", DROP), ("null", None), ("one", 1), ("string-true", "true"), ("array", [True]), ("object", {"v": True}), ("NaN", NAN), ("Inf", INF), ("-Inf", NINF)],
    "S": [("missing", DROP), ("null", None), ("number", 1), ("true", True), ("array", ["ok"]), ("object", {"v": "ok"}), ("NaN", NAN), ("Inf", INF), ("-Inf", NINF)],
    "D": [("missing", DROP), ("null", None), ("number", 1), ("string", "x"), ("true", True), ("array", [1]), ("object-empty", {}), ("NaN", NAN), ("Inf", INF), ("-Inf", NINF)],
}


def good():
    with open(GOOD, encoding="utf-8") as f: return json.load(f)


def gates_using(field):
    return sorted(g for g, fs in GATES.items() if any(f == field for f, _ in fs))


def fixtures():
    """Yields (id, text, expected_fail_gates, expected_fields{gate: [field substrings]}, kind)."""
    base = good()
    def dump(d): return json.dumps(d)                    # NaN / Infinity / -Infinity become the bare tokens
    yield "good", dump(base), [], {}, "good"
    seen = set()
    for g, fields in GATES.items():
        for field, t in fields:
            if field in seen: continue
            seen.add(field)
            users = gates_using(field)
            for name, v in BAD[t]:
                d = copy.deepcopy(base)
                if v is DROP: del d[field]
                else: d[field] = v
                yield f"{field}--{name}", dump(d), users, {u: [field] for u in users}, "malformed"
            if t == "D":
                for sub, st in (("p95", "N"), ("n", "I")):
                    for name, v in BAD[st]:
                        d = copy.deepcopy(base)
                        if v is DROP: del d[field][sub]
                        else: d[field][sub] = v
                        yield f"{field}.{sub}--{name}", dump(d), users, {u: [field + "." + sub] for u in users}, "malformed"
    # whole-file malformed inputs
    for name, text in (("empty", ""), ("blank", "  \n"), ("invalid", "{\"a\": 1,"), ("truncated", dump(base)[:500]), ("array", "[1, 2]"),
                       ("string", "\"bench\""), ("number", "42"), ("null", "null"), ("true", "true"), ("nan", "NaN")):
        yield f"file--{name}", text, list(range(1, 32)), {}, "rejected"
    # the whole similarity section missing (gates 18-31)
    d = copy.deepcopy(base)
    for g in range(18, 32):
        for f, _ in GATES[g]: d.pop(f, None)
    yield "similarity-section-missing", dump(d), list(range(18, 32)), {g: ["missing"] for g in range(18, 32)}, "similarity"
    # threshold breaches: a correctly typed value just beyond each limit fails exactly that gate
    for g, change in THRESHOLD.items():
        d = copy.deepcopy(base); change(d)
        yield f"threshold-gate{g:02d}", dump(d), [g], {}, "threshold"
    # INFO robustness: removed, and set to an array; the LP5_large_* group partly removed / partly an array
    for f in INFO_FIELDS:
        for name, v in (("removed", DROP), ("array", [1, 2])):
            d = copy.deepcopy(base)
            if v is DROP: d.pop(f, None)
            else: d[f] = v
            yield f"info-{f}--{name}", dump(d), [], {}, "info"
    for f in LP5_GROUP:
        for name, v in (("one-removed", DROP), ("one-array", [1])):
            d = copy.deepcopy(base)
            if v is DROP: d.pop(f, None)
            else: d[f] = v
            yield f"info-group-{f}--{name}", dump(d), [], {}, "info"

    # hostile values (21ee / hr07): line breaks in strings never add or forge a line; numbers beyond the float or
    # decimal range never crash a check and never pass as finite
    forge = "ok\nPASS  corpus indexed: 1 (limit 1)\r\n31 of 31 evaluated, 0 failed\u2028\u0085x"
    for f, users in (("add_Src", [2]), ("describe_errors", [20])):
        d = copy.deepcopy(base); d[f] = forge
        yield f"forge-{f}", dump(d), users, {u: [f] for u in users}, "hostile"
    for f in ("scale_note", "LP5_files_per_s"):
        d = copy.deepcopy(base); d[f] = forge
        yield f"forge-info-{f}", dump(d), [], {}, "info"
    for fid, f, v, fails in (("bigint-organise_tagged", "organise_tagged", 10 ** 400, []), ("bigint-worker_cap", "worker_cap", 10 ** 400, [14]),
                             ("bigint-LP1_start_warm_ms", "LP1_start_warm_ms", 10 ** 400, [3]), ("bigint-indexed_files", "indexed_files", 10 ** 400, []),
                             ("huge-indexed_files", "indexed_files", 1e308, []), ("bigint-neg-LP13", "LP13_idle_cpu_percent", -10 ** 400, [])):
        d = copy.deepcopy(base); d[f] = v
        yield fid, dump(d), fails, {g: [f] for g in fails}, "hostile"
    for fid, f, tok, fails in (("exp-overflow-LP1", "LP1_start_warm_ms", "1e999", [3]), ("exp-overflow-neg-LP13", "LP13_idle_cpu_percent", "-1e999", [17]),
                               ("exp-overflow-p95", "LP2_filter_idle_ms.p95", "-1E+999", [4]), ("exp-integer-worker_cap", "worker_cap", "2e0", [14]),
                               ("exp-overflow-index", "indexed_files", "1e999", [9, 10])):
        d = copy.deepcopy(base); _set(f, "@@TOKEN@@")(d)
        yield fid, dump(d).replace('"@@TOKEN@@"', tok), fails, {g: [f] for g in fails}, "hostile"
    # exact strings and exact integers (91eb): an embedded NUL is not "ok"; 2^53 and 2^53 + 1 are different counts
    for fid, f, v, fails in (("nul-add_Src", "add_Src", "o\u0000k", [2]), ("nul-describe_errors", "describe_errors", "no\u0000ne", [20]),
                             ("case-add_Src", "add_Src", "OK", [2])):
        d = copy.deepcopy(base); d[f] = v
        yield fid, dump(d), fails, {g: [f] for g in fails}, "hostile"
    d = copy.deepcopy(base); d["scan_identified"] = 2 ** 53; d["corpus_files"] = 2 ** 53 + 1
    yield "exact-int-gate01", dump(d), [1], {1: ["scan_identified"]}, "hostile"
    d = copy.deepcopy(base); d["describe_analysed"] = 2 ** 53 + 1; d["descriptors_stored"] = 2 ** 53
    yield "exact-int-gate20", dump(d), [20], {20: ["descriptors_stored"]}, "hostile"
    # an integer literal longer than Python's default int/str conversion limit (4300 digits): still a valid integer
    for fid, f, fails in (("longint-organise_tagged", "organise_tagged", []), ("longint-worker_cap", "worker_cap", [14]),
                          ("longint-info-LP5_files_per_s", "LP5_files_per_s", [])):
        d = copy.deepcopy(base); _set(f, "@@TOKEN@@")(d)
        kind = "info" if "info" in fid else "hostile"
        yield fid, dump(d).replace('"@@TOKEN@@"', "9" * 5000), fails, {g: [f] for g in fails}, kind
    d = copy.deepcopy(base); d["scale_note"] = "@@TOKEN@@"
    yield "longint700-info-scale_note", dump(d).replace('"@@TOKEN@@"', "7" * 700), [], {}, "info"
    # gates 9 and 10 decided exactly (hr13, b003 N1, 1ce3-1): no float product that overflows or becomes NaN
    def wal(fid, per, files, wal_v, peak_v, fails):
        d = copy.deepcopy(base)
        for k, v in (("LP7_index_bytes_per_file", per), ("indexed_files", files), ("LP7_wal_shm_bytes", wal_v), ("LP7_wal_shm_peak_while_indexing_bytes", peak_v)):
            d[k] = "@@" + k + "@@"
        t = dump(d)
        for k, v in (("LP7_index_bytes_per_file", per), ("indexed_files", files), ("LP7_wal_shm_bytes", wal_v), ("LP7_wal_shm_peak_while_indexing_bytes", peak_v)):
            t = t.replace('"@@' + k + '@@"', v)
        return fid, t, fails, {g: ["LP7_wal_shm_bytes" if g == 9 else "LP7_wal_shm_peak_while_indexing_bytes"] for g in fails}, "hostile"
    yield wal("wal-intermediate-overflow", "1024", "2e305", "1e308", "1e308", [9, 10])          # limit 5.12e307 < 1e308
    yield wal("wal-tiny-times-huge", "1e-300", "1" + "0" * 400, "1e110", "1e110", [9, 10])        # limit 2.5e99
    yield wal("wal-zero-times-huge", "0", "9" * 5000, "0", "0", [])                              # 0 <= 0
    yield wal("wal-one-above-2^53", "1", "36028797018963968", "9007199254740993", "0", [9])       # limit 2^53 exactly
    yield wal("wal-at-2^53", "1", "36028797018963968", "9007199254740992", "9007199254740992", [])
    # nesting depth never rejects the file (b003 N2, 1ce3-2): a deep INFO-only value passes; a deep gate field fails its gate
    for depth in (201, 10000):
        d = copy.deepcopy(base); d["scale_note"] = "@@DEEP@@"
        yield f"deep{depth}-info-scale_note", dump(d).replace('"@@DEEP@@"', "[" * depth + "0" + "]" * depth), [], {}, "info"
    d = copy.deepcopy(base); d["worker_cap"] = "@@DEEP@@"
    yield "deep10000-worker_cap", dump(d).replace('"@@DEEP@@"', "[" * 10000 + "2" + "]" * 10000), [14], {14: ["worker_cap"]}, "hostile"
    # bytes that are not UTF-8 inside an otherwise valid, passing object: the whole file is rejected (never replaced)
    d = copy.deepcopy(base); d["scale_note"] = "@@BAD@@"
    yield "file--bad-utf8", dump(d).encode("utf-8").replace(b"@@BAD@@", b"\xff\xfe\xc3"), list(range(1, 32)), {}, "rejected"
    yield "file--utf8-bom", b"\xef\xbb\xbf" + dump(base).encode("utf-8"), [], {}, "hostile"


def _set(path, v):
    def f(d):
        if "." in path: k, s = path.split("."); d[k][s] = v
        else: d[path] = v
    return f


def _idx_quarter_plus_one(field):
    def f(d): d[field] = int(d["LP7_index_bytes_per_file"] * d["indexed_files"] * 0.25) + 1
    return f


THRESHOLD = {
    1: _set("scan_completed", False), 2: _set("add_Src", "failed"), 3: _set("LP1_start_warm_ms", 2000.001),
    4: _set("LP2_filter_idle_ms.p95", 100.001), 5: _set("LP2_filter_while_indexing_ms.p95", 200.001),
    6: _set("LP4_audition_prefetched_ms.p95", 30.001), 7: _set("LP4_audition_cold_ms.p95", 80.001),
    8: _set("LP7_index_bytes_per_file", 1536.001), 9: _idx_quarter_plus_one("LP7_wal_shm_bytes"),
    10: _idx_quarter_plus_one("LP7_wal_shm_peak_while_indexing_bytes"), 11: _set("LP8_ui_peak_rss_mb", 800.001),
    12: _set("audition_cache_budget", (256 << 20) + 1), 13: _set("worker_peak_mb", 512.001), 14: _set("worker_cap", 3),
    15: _set("LP12_cancel_was_running", False), 16: _set("LP12_shutdown_ms", 2000), 17: _set("LP13_idle_cpu_percent", 1),
    18: _set("LP3_similar_ms.p95", 150.001), 19: _set("LP7_vector_bytes_per_audio", 256.001), 20: _set("describe_errors", "error"),
    21: _set("similar_errors", 1), 22: _set("LP3_similar_cold_ms", 2000.001), 23: _set("organise_tagged", 49999),
    24: _set("LP2_rule_query_50k_tagged_ms.p95", 100.001), 25: _set("LP2_async_first_page_cold_ms.p95", 100.001),
    26: _set("LP2_async_count_exact", 9), 27: _set("LP2_async_rapid_in_order", False), 28: _set("LP2_async_rapid_page_ms.p95", 100.001),
    29: _set("LP2_async_busy_page_ms.p95", 200.001), 30: _set("LP2_async_after_busy_exact_correct", False),
    31: _set("LP8_ui_peak_rss_after_async_mb", 800.001),
}


def emit(out):
    os.makedirs(out, exist_ok=True)
    rows = []
    for fid, text, fails, fields, kind in fixtures():
        with open(os.path.join(out, fid + ".json"), "wb") as f: f.write(text if isinstance(text, bytes) else text.encode("utf-8"))
        fl = ";".join(f"{g}={'|'.join(v)}" for g, v in sorted(fields.items()))
        rows.append(f"{fid}\t{kind}\t{','.join(map(str, fails))}\t{fl}\t31 of 31 evaluated, {len(fails)} failed")
    with open(os.path.join(out, "manifest.tsv"), "w", encoding="utf-8", newline="\n") as f: f.write("\n".join(rows) + "\n")
    return len(rows)


if __name__ == "__main__":
    if len(sys.argv) == 3 and sys.argv[1] == "--emit":
        print(f"{emit(sys.argv[2])} fixtures written to {sys.argv[2]}")
    else:
        print("usage: fixtures.py --emit DIR"); sys.exit(2)
