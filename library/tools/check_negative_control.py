#!/usr/bin/env python3
"""Negative control verdict (N09 SLD-G1a-014): the session succeeded by itself, the monitor flagged EXACTLY the one
planted write into the source root, and nothing else (no other offence, no socket)."""
import json, sys

r = json.load(open(sys.argv[1]))
if "runs" in r:                                   # Linux report
    fs, st = r["runs"]["full_session"], r["runs"]["product_selftest"]
    assert fs["exit_code"] == 0, "the session failed by itself"
    offences = fs["outside_allowed_roots"] + st["outside_allowed_roots"]
    sockets = fs["network_sockets"] + st["network_sockets"]
else:                                             # Windows (Process Monitor) report
    offences, sockets = r["outside_allowed_roots"], r["network_sockets"]
assert len(offences) == 1 and "planted-by-negative-control" in offences[0], offences
assert not sockets, sockets
assert r["pass"] is False
print("negative control detected; only offence:", offences[0])
