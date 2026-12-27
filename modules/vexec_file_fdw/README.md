# vexec_file_fdw

Build with `make && make install` using PostgreSQL 19 PGXS. The FDW
can run independently. Loading vexec enables the optional column reader.

```sql
CREATE EXTENSION vexec_file_fdw;
CREATE SERVER local_files FOREIGN DATA WRAPPER vexec_file_fdw;
CREATE FOREIGN TABLE events(id bigint, payload text) SERVER local_files
  OPTIONS (filename '/data/events.tsv', parallel_workers '2');
```

Only a superuser or a member of pg_read_server_files can set file options.
Grant table SELECT to authorize other readers. Programs are unsupported.
COPY handles text, CSV (including quoted newlines) and binary data. Binary
uses row iteration. Standard file options include format, header, null,
delimiter, quote, escape and encoding.

For stable, headerless text files in database encoding, parallel_workers
makes a partial path available. Readers claim byte ranges in shared
memory. SIMD searches for LF boundaries and COPY parses complete records.
Use LF or CRLF records and keep files unchanged through the scan. Long
records may span several ranges. Use the default serial path for CSV,
binary, streams or non-seekable input.
