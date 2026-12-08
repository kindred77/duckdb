# dbclient

MySQL text-protocol client for this DuckDB-based yihudb branch. SQL uses DuckDB syntax and its native catalog, types, functions and planner. This is not a MySQL SQL dialect emulator.

Build with `BUILD_YIHUDB_PROGRAMS=ON`, then build targets `dbserver dbclient`. The client links the protocol library, replxx, indicators and the repository's existing utf8proc library; it does not link the DuckDB engine.

```text
dbserver --database :memory: --host 127.0.0.1 --port 21108
dbclient --host 127.0.0.1 --port 21108 -c "SELECT sum(i) FROM range(1000) t(i)"
dbclient --port 21108 -f input.sql --format csv
dbclient --port 21108 -p
```

Interactive input uses replxx, in-memory history (1000 entries), paste, continuation prompts, Ctrl-R search, Ctrl-C and Ctrl-D. Password input is separate from SQL/history and requires a terminal. Windows arguments and file paths use UTF-8 conversion from native wide arguments. Real console editing/password/paste needs platform acceptance; automated stream-input tests do not establish visual console behavior.

Redirected stdout defaults to TSV; `--format table|tsv|csv`, `--headers on|off` and `--color auto|always|never` are available. stdout contains results; summaries/errors/progress go to stderr. Redirected streams receive no generated color/animation escapes. TSV escapes backslash/tab/newline/CR; CSV quotes every non-NULL field and doubles quotes; NULL is unquoted `\N`, empty string is distinct. Binary cells are byte-preserving; select a SQL encoding such as `hex` when textual output is needed. Table widths use a bounded sample (64 rows / 1 MiB), then stream rows. The session API also supports discard-with-drain and abort-with-close; it has no collecting query API.

`--query-timeout-ms N` enables client cancellation; interactive Ctrl-C uses the same control connection. A numeric peer address avoids a second DNS lookup. The monitor opens one additional authenticated connection, observes the first active QueryId and sends `KILL QUERY <ConnectionId> QUERY_ID <QueryId>`. It never retargets a newer generation. Progress is the native estimate or indeterminate; 100% while still active means finalizing. Reserve a server connection slot for control. If control is unavailable, failure is reported; this client option is not a hard execution deadline. Use server `--query-timeout-ms` for the native per-statement bound. Blocking/non-interruptible native operations retain native cancellation limits.

MySQL protocol does not imply support for arbitrary MySQL SET statements, prepared/binary statements or TLS. Integer/decimal precision and NULL/BLOB values are preserved. Native temporal and compound types are advertised as strings to preserve DuckDB's full range/precision. `DATABASE()` is a session-local alias for the selected schema; `current_database()` reports the native catalog. DuckDB `USE` and transactions retain native semantics.

Tests are the repository's Catch bundle (`[mysql_client]`, `[mysql_terminal]`, plus server/session/wire controls) and `test/program/test_program_cli.py --server <exe> --client <exe> --work-dir <new-directory> [--mysql <independent-client>]`. See `dev_docs/yihudb_migration` for evidence and untested platform boundaries. Vendor provenance and complete notices live beside the sources in `third_party/replxx` and `third_party/indicators`.
