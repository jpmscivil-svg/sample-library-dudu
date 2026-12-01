# SQLite 3.54.1 amalgamation (public domain)

- Source ID: 2026-10-16 14:45:20 555e07ef33f69a0957d24d8e555b702464a131d6f1607f4c3c1e4551e8e6ca76
- Local copy obtained from the npm package better-sqlite3 13.2.0 (deps/sqlite3), because sqlite.org is not reachable from the development VM.
- **Provenance check:** CI job `sqlite-provenance` downloads the official `sqlite-amalgamation-3540100.zip` from sqlite.org and requires `sqlite3.c` and `sqlite3.h` to be byte-identical to these files. The build is only trusted if that job passes.
- Licence: public domain (https://www.sqlite.org/copyright.html).
- Compile options are set in library/CMakeLists.txt (threadsafe=2, no extension loading, temp_store default MEMORY, secure delete, NOFOLLOW used at open).
