# L0b WP7 / T-L11: checks an sld_bench JSON against the N01 §10 budgets and the owner budget (UI 800 MB, audition cache
# 256 MB, workers 512 MB each). Synthetic library on a CI runner; real-PC figures are P-1a. L-P5 is reported, not gated
# (N01 marks it unproven). Prints one line per budget; exit 1 if any gated budget fails.
import json, sys
b = json.load(open(sys.argv[1]))
rows, bad = [], 0
def gate(name, value, limit, ok):
    global bad
    rows.append(f"{'PASS' if ok else 'FAIL'}  {name}: {value} (limit {limit})"); bad += not ok
def report(name, value): rows.append(f"INFO  {name}: {value}")
gate("corpus indexed", b["scan_identified"], f"== {b['corpus_files']}", b["scan_completed"] is True and b["scan_identified"] == b["corpus_files"])
gate("sources registered", [b[k] for k in ("add_Src", "add_Src2", "add_Src3")], "all ok", all(b[k] == "ok" for k in ("add_Src", "add_Src2", "add_Src3")))
gate("L-P1 start, warm (ms)", b["LP1_start_warm_ms"], "<= 2000", b["LP1_start_warm_ms"] <= 2000)
gate("L-P2 filter p95 idle (ms)", b["LP2_filter_idle_ms"]["p95"], "<= 100", b["LP2_filter_idle_ms"]["p95"] <= 100 and b["LP2_filter_idle_ms"]["n"] >= 100)
gate("L-P2 filter p95 while indexing (ms)", b["LP2_filter_while_indexing_ms"]["p95"], "<= 200", b["LP2_filter_while_indexing_ms"]["p95"] <= 200 and b["LP2_filter_while_indexing_ms"]["n"] >= 100)
gate("L-P4 audition prefetched p95 (ms)", b["LP4_audition_prefetched_ms"]["p95"], "<= 30", b["LP4_audition_prefetched_ms"]["p95"] <= 30)
gate("L-P4 audition first after start, incl. worker start (ms)", b["LP4_first_audition_after_start_ms"], "<= 80", b["LP4_first_audition_after_start_ms"] <= 80)
report("L-P4 audition not-yet-decoded p95, OS cache warm (ms)", b["LP4_audition_cold_ms"]["p95"])
report("L-P5 small files (files/s)", b["LP5_files_per_s"])
report("L-P5 large files (files/s, MB/s, MB)", (b.get("LP5_large_files_per_s"), b.get("LP5_large_mb_per_s"), b.get("LP5_large_mb")))
gate("L-P7 index bytes per file", b["LP7_index_bytes_per_file"], "<= 1536", b["LP7_index_bytes_per_file"] <= 1536)
idx = b["LP7_index_bytes_per_file"] * b["indexed_files"]
gate("L-P7 WAL+SHM after indexing (bytes)", b["LP7_wal_shm_bytes"], f"<= 25% of index ({int(idx * 0.25)})", b["LP7_wal_shm_bytes"] <= idx * 0.25)
gate("L-P8 UI process (MB)", b["LP8_ui_peak_rss_mb"], "<= 800", b["LP8_ui_peak_rss_mb"] <= 800)
gate("audition cache budget (bytes)", b["audition_cache_budget"], "== 256 MB", b["audition_cache_budget"] == 256 << 20 and b["audition_cache_bytes"] <= b["audition_cache_budget"])
if "worker_peak_rss_mb" in b: gate("worker peak (MB)", b["worker_peak_rss_mb"], "<= 512", b["worker_peak_rss_mb"] <= 512)
gate("worker cap", b["worker_cap"], "== 2", b["worker_cap"] == 2)
gate("L-P12 cancel signalled (ms)", b["LP12_cancel_signalled_ms"], "< 100", b["LP12_cancel_signalled_ms"] < 100 and b["LP12_cancel_was_running"] is True)
report("L-P12 cancel quiescent (ms)", b["LP12_cancel_quiescent_ms"])
gate("L-P12 shutdown (ms)", b["LP12_shutdown_ms"], "< 2000", b["LP12_shutdown_ms"] < 2000)
gate("L-P13 idle CPU (%)", b["LP13_idle_cpu_percent"], "< 1", b["LP13_idle_cpu_percent"] < 1)
print("\n".join(rows)); print(f"{bad} budget(s) failed"); sys.exit(1 if bad else 0)
