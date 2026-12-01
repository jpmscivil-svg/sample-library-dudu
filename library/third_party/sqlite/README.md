# SQLite 3.54.1 amalgamation (public domain)

- Source ID: 2026-10-16 14:45:20 555e07ef33f69a0957d24d8e555b702464a131d6f1607f4c3c1e4551e8e6ca76
- Files: `sqlite3.c`, `sqlite3.h`, expected to be byte-identical to the official `sqlite-amalgamation-3540100.zip`.
- The development VM cannot reach sqlite.org. These copies come from the rusqlite repository
  (`libsqlite3-sys/sqlite3/`, which vendors the official amalgamation). They are trusted only because the CI job
  `sqlite-provenance` downloads `https://www.sqlite.org/2026/sqlite-amalgamation-3540100.zip` and requires byte identity.
- History: 3.54.1 from an npm package was rejected by the same check (custom amalgamation build). 3.52.0 (official,
  provenance-checked) was used for G1a review N08 and replaced after N09 SLD-G1a-005: upstream WITHDREW 3.52.0
  (sqlite.org/releaselog/3_52_0.html). 3.54.1 (2026-10-16) is the current release; nothing after 3.52.0 is withdrawn.
- Licence: public domain (https://www.sqlite.org/copyright.html).
- Compile options: library/CMakeLists.txt (threadsafe=2, no extension loading, temp_store MEMORY, secure delete,
  double-quoted strings off, foreign keys on). Databases are opened with SQLITE_OPEN_NOFOLLOW.
