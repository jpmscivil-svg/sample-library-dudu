# SQLite 3.52.0 amalgamation (public domain)

- Source ID: 2026-03-06 16:01:44 557aeb43869d3585137b17690cb3b64f7de6921774daae9e56403c3717dceab6
- Files: `sqlite3.c`, `sqlite3.h` exactly as shipped in the official `sqlite-autoconf-3520000.tar.gz`
  (tarball SHA-256 f6b50b0c103392af32a8be15b2b9d25959de9a00a70c3979128aafeaa5338b3f).
- The development VM cannot reach sqlite.org, so the tarball was taken from the npm package `sqlite3@6.0.1` (`deps/`).
  An earlier 3.54.1 copy taken from better-sqlite3 was **rejected** by the provenance check: it is a custom amalgamation
  build, not byte-identical to sqlite.org.
- **Provenance check:** CI job `sqlite-provenance` downloads `https://www.sqlite.org/2026/sqlite-autoconf-3520000.tar.gz`,
  requires the tarball SHA-256 above, and requires `sqlite3.c` / `sqlite3.h` to be byte-identical to these files.
- Licence: public domain (https://www.sqlite.org/copyright.html).
- Compile options are set in library/CMakeLists.txt (threadsafe=2, no extension loading, temp_store MEMORY, secure delete,
  double-quoted strings off). Databases are opened with SQLITE_OPEN_NOFOLLOW.
