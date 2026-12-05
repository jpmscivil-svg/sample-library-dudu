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
report("L-P4 audition first after start, incl. worker start (ms)", b["LP4_first_audition_after_start_ms"])
gate("L-P4 audition not-yet-decoded p95, OS cache warm (ms)", b["LP4_audition_cold_ms"]["p95"], "<= 80 over >= 20 files", b["LP4_audition_cold_ms"]["p95"] <= 80 and b["LP4_audition_cold_ms"]["n"] >= 20)
report("L-P5 small files (files/s)", b["LP5_files_per_s"])
report("L-P5 large files (files/s, MB/s, MB)", (b.get("LP5_large_files_per_s"), b.get("LP5_large_mb_per_s"), b.get("LP5_large_mb")))
gate("L-P7 index bytes per file", b["LP7_index_bytes_per_file"], "<= 1536", b["LP7_index_bytes_per_file"] <= 1536)
idx = b["LP7_index_bytes_per_file"] * b["indexed_files"]
gate("L-P7 WAL+SHM after indexing (bytes)", b["LP7_wal_shm_bytes"], f"<= 25% of index ({int(idx * 0.25)})", b["LP7_wal_shm_bytes"] <= idx * 0.25)
gate("L-P7 WAL+SHM peak while indexing (bytes)", b["LP7_wal_shm_peak_while_indexing_bytes"], f"<= 25% of index ({int(idx * 0.25)})", b["LP7_wal_shm_peak_while_indexing_bytes"] <= idx * 0.25)
gate("L-P8 UI process (MB)", b["LP8_ui_peak_rss_mb"], "<= 800", b["LP8_ui_peak_rss_mb"] <= 800)
gate("audition cache budget (bytes)", b["audition_cache_budget"], "== 256 MB", b["audition_cache_budget"] == 256 << 20 and b["audition_cache_bytes"] <= b["audition_cache_budget"])
gate("worker peak (MB, every worker of the run incl. large files)", b["worker_peak_mb"], "<= 512", 0 < b["worker_peak_mb"] <= 512)
if "worker_peak_rss_mb" in b: report("reaped children ru_maxrss (MB, POSIX; NOT worker memory: Linux keeps the fork-time high-water mark across exec, so it includes the parent pages shared at fork)", b["worker_peak_rss_mb"])
gate("worker cap", b["worker_cap"], "== 2", b["worker_cap"] == 2)
gate("L-P12 cancel takes effect (a running scan stops)", b["LP12_cancel_was_running"], "true", b["LP12_cancel_was_running"] is True)
report("L-P12 cancel signalled (ms; an atomic flag)", b["LP12_cancel_signalled_ms"])
report("L-P12 cancel quiescent (ms; N01: reported separately)", b["LP12_cancel_quiescent_ms"])
gate("L-P12 shutdown (ms)", b["LP12_shutdown_ms"], "< 2000", b["LP12_shutdown_ms"] < 2000)
gate("L-P13 idle CPU (%)", b["LP13_idle_cpu_percent"], "< 1", b["LP13_idle_cpu_percent"] < 1)
# L0c/L0d (D5)
if "LP3_similar_ms" in b:
    gate("L-P3 similarity p95 (ms, real descriptors, global + family)", b["LP3_similar_ms"]["p95"], "<= 150 over >= 100", b["LP3_similar_ms"]["p95"] <= 150 and b["LP3_similar_ms"]["n"] >= 100)
    gate("L-P7 vector bytes per audio (stored pages per descriptor)", b["LP7_vector_bytes_per_audio"], "<= 256", b["LP7_vector_bytes_per_audio"] <= 256)
    # B3-16: the figures above must come from real work - every file analysed, every query answered with k hits
    gate("similarity analysis complete", (b["describe_analysed"], b["descriptors_stored"], b["describe_failed"], b["describe_remaining"], b["describe_errors"]),
         "analysed == stored > 0, 0 failed, 0 remaining, no error (B4-08)",
         int(b["describe_analysed"]) > 0 and int(b["describe_analysed"]) == int(b["descriptors_stored"]) and int(b["describe_failed"]) == 0
         and int(b["describe_remaining"]) == 0 and b["describe_errors"] == "none")
    gate("similarity queries answered", (b["similar_errors"], b["similar_short_results"]), "0 errors, 0 short", int(b["similar_errors"]) == 0 and int(b["similar_short_results"]) == 0)
    gate("L-P3 cold similarity query incl. index rebuild (ms)", b["LP3_similar_cold_ms"], "<= 2000", b["LP3_similar_cold_ms"] <= 2000)
    gate("50k items tagged for the rule queries", b["organise_tagged"], ">= 50000", int(b["organise_tagged"]) >= 50000)
    gate("L-P2 rule query p95 with 50k tagged, same view again (ms)", b["LP2_rule_query_50k_tagged_ms"]["p95"], "<= 100", b["LP2_rule_query_50k_tagged_ms"]["p95"] <= 100 and b["LP2_rule_query_50k_tagged_ms"]["n"] >= 100)
    report("L-P2 rule query, first after a user-data change (cold; max of 4 rules, ms) - NOT gated, disclosed", b["LP2_rule_query_cold_ms"]["max"] if "max" in b["LP2_rule_query_cold_ms"] else b["LP2_rule_query_cold_ms"])
    # SLD-G2a (N25): the shell shows the first page at once and counts in the background - the response is the first page
    gate("L-P2 first page, cold (first after a user-data change), count in the background: p95 (ms)", b["LP2_async_first_page_cold_ms"]["p95"], "<= 100",
         b["LP2_async_first_page_cold_ms"]["p95"] <= 100 and b["LP2_async_first_page_cold_ms"]["n"] >= 8)
    gate("background counts exact and correct (cold views)", (b["LP2_async_count_exact"], b["LP2_async_count_wrong"]), "8 exact, 0 wrong",
         int(b["LP2_async_count_exact"]) == 8 and int(b["LP2_async_count_wrong"]) == 0)
    gate("rapid view changes: newest count delivered, never an older one after it", (b["LP2_async_rapid_newest_delivered"], b["LP2_async_rapid_in_order"]), "true, true",
         b["LP2_async_rapid_newest_delivered"] is True and b["LP2_async_rapid_in_order"] is True)
    gate("L-P2 page p95 during rapid view changes (ms)", b["LP2_async_rapid_page_ms"]["p95"], "<= 100", b["LP2_async_rapid_page_ms"]["p95"] <= 100)
    gate("L-P2 page p95 while editing + indexing with counts running (ms)", b["LP2_async_busy_page_ms"]["p95"], "<= 200",
         b["LP2_async_busy_page_ms"]["p95"] <= 200 and b["LP2_async_busy_page_ms"]["n"] >= 10)
    gate("count exact and correct once the data is still", b["LP2_async_after_busy_exact_correct"], "true", b["LP2_async_after_busy_exact_correct"] is True)
    gate("L-P8 UI process peak incl. the background count (MB)", b["LP8_ui_peak_rss_after_async_mb"], "<= 800", b["LP8_ui_peak_rss_after_async_mb"] <= 800)
    report("pages measured while the source was being indexed", b["LP2_async_busy_pages_while_indexing"])
    report("background count completion, cold views (ms) - reported (the page does not wait for it)", b["LP2_async_count_completion_cold_ms"])
    report("counts delivered while editing + indexing: exact / labelled stale", (b["LP2_async_busy_exact"], b["LP2_async_busy_stale"]))
    report("similarity analysis rate (files/s)", b.get("describe_per_s"))
    report("facts upgrade rate (rows/s)", b.get("facts_upgrade_per_s"))
report("scale", b.get("scale_note"))
report("L-P8 note", "headless session (no UI table); the shell's own figure is P-1a")
print("\n".join(rows)); print(f"{bad} budget(s) failed"); sys.exit(1 if bad else 0)
