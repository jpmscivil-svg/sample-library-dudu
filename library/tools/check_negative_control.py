#!/usr/bin/env python3
"""Negative control verdict (N09 SLD-G1a-014): the session succeeded by itself, the capture covered the whole session
(tail sentinel seen), the monitor flagged the planted write into the source root, and NOTHING else: every offence names
the planted file (its create and its write may be separate rows), no socket."""
import json, sys

r = json.load(open(sys.argv[1]))
if "runs" in r:                                   # Linux report
    fs, st = r["runs"]["full_session"], r["runs"]["product_selftest"]
    assert fs["exit_code"] == 0, "the session failed by itself"
    assert fs["tail_sentinel_seen"], "capture incomplete"
    offences = fs["outside_allowed_roots"] + st["outside_allowed_roots"]
    sockets = fs["network_sockets"] + st["network_sockets"]
else:                                             # Windows (Process Monitor) report
    offences, sockets = r["outside_allowed_roots"], r["network_sockets"]
    assert r["tail_sentinel_seen"], "capture incomplete"
assert offences and all("planted-by-negative-control" in o for o in offences), offences
assert not sockets, sockets
assert r["pass"] is False
print("negative control detected; offences (all the planted file):", offences)
