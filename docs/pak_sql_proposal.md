# Proposal for read-only SQL queries over SMPA packages

**Status** — Design for review. The commands below describe a proposed tool.

A build engineer should be able to ask which textures take up the most
space across a release, or which paths appear in multiple packages, without
extracting assets or having access to the build machine's cache.

## Proposed interface

Add a headless C++ tool under `tools/pak_sql/` using the vendored SQLite
build. One invocation opens one or more PAKs and runs one query.

```sh
pak_sql world.pak textures.pak --sql "SELECT package, COUNT(*) FROM pak_entries GROUP BY package"
```

Emit one JSON object per row on stdout and diagnostics on stderr. Return
0 for a successful query (including zero rows), 1 for a package or query
failure and 64 for invalid CLI arguments. Open all inputs before emitting
rows. Consumers must discard partial output on failure.

### Which textures occupy the most space?

```sql
SELECT package, path, size AS stored_bytes
FROM pak_entries
WHERE kind = 'Texture'
ORDER BY size DESC, package_id, slot
LIMIT 20;
```

### Which assets share a kind and path across packages?

```sql
SELECT kind, path, COUNT(DISTINCT package_id) AS packages
FROM pak_entries
GROUP BY kind, path
HAVING COUNT(DISTINCT package_id) > 1
ORDER BY kind, path;
```

A match identifies potential overlap. The bytes may differ. The query
reports all providers without applying runtime mount precedence.

## Row contract

Expose one row per [PakTocEntry](../engine/include/Engine/Asset/pak.h).
Use `(package_id, slot)` to identify a row within an invocation. Reject
duplicate input files. Package IDs follow argument order, starting at 1.

| Column | SQLite type | Meaning |
| --- | --- | --- |
| package_id | INTEGER | Input ordinal |
| package | TEXT | Input file path |
| slot | INTEGER | Stable slot within this package |
| kind | TEXT | Engine kind name, e.g. Texture |
| path | TEXT | Full VFS path from the table of contents |
| path_hash | TEXT | 16 lowercase hex digits preserving all unsigned 64 bits |
| flags | INTEGER | Raw entry flags |
| offset | INTEGER | Byte position of the stored payload |
| size | INTEGER | Stored bytes including any LZ4 wrapper, excluding padding |
| crc32 | INTEGER | Unsigned CRC recorded for the stored bytes |

Reject offsets and sizes outside SQLite's signed 64-bit range with a
diagnostic. Summed sizes measure stored payload bytes only. They exclude
archive metadata and alignment and cannot predict resident GPU memory.

## Implementation boundary

1. Open each file with [PakReader::OpenFile](../engine/src/Asset/pak.cpp).
   Keep readers alive until the connection and its cursors close. Treat
   inputs as immutable for the invocation. Reopen after a recook.
2. Register a read-only SQLite virtual table on a private in-memory
   connection. Each cursor walks the readers' `Entries()` independently
   so self-joins work. Start with a scan. If profiling warrants it,
   use `FindBySlot()` for equality on both package ID and slot.
3. Accept a single read-only SELECT, including WITH queries. Omit
   `xUpdate`, disable extension loading, and use an authorizer to deny
   writes, ATTACH, PRAGMA and access outside the approved query surface.
   Only command-line arguments can select files.
4. Keep this target separate from the runtime. Never call `Payload()`
   for metadata queries. A successful query validates the directory only.
   Use the existing package verification path for payload integrity.

The [artifact cache](../tools/artifact_cache/src/artifact_cache.cpp) tracks
build artifacts. Reading the shipped directory directly also works on a
clean machine with only release files. No schema migration, persistent
index, changes to SMPA or new engine dependency are required.

## Acceptance tests for implementation

- Compare raw and LZ4 rows with the native reader, including a high-bit
  path hash, a quoted Unicode path and a zero-length payload.
- Query two packages with overlapping slots and paths. Check the examples,
  a self-join, an empty result and deterministic ordering for tied sizes.
- Fail before output when the second directory is corrupt. Corrupt only a
  payload and confirm metadata still queries successfully while full
  verification fails. Instrument reads to confirm no payload fetches.
- Reject writes, ATTACH, extension loading and trailing statements.
  Check exit codes, JSON escaping and unchanged input bytes.

## Decision for review

Is local inspection enough, or do remote clients need a shared build
history? Start locally. If shared history is required, a separate publisher
could send rows keyed by build and package identity to Microsoft SQL Server.
Keep credentials and network access out of the game runtime. Payload export,
dependency decoding and a network SQL endpoint are outside this first pass.
