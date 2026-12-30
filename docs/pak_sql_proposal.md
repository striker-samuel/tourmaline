# Read-only SQL queries over SMPA packages

For authoring data, use [project_sql](project_sql.md). It can query offline
workspaces, published revisions and project registries without cooked files.

Build the headless C++ tool from a configured top-level checkout. It links
the engine reader and vendored SQLite. It needs no running game, GPU context,
artifact cache or database server.

```sh
cmake --build build --target pak_sql
ctest --test-dir build -R '^pak_sql_tests$' --output-on-failure
```

The test requires Python and BUILD_TESTING. Run the executable from its
output directory with one or more direct PAK paths and one SQLite query.

```sh
pak_sql world.pak textures.pak --sql "SELECT package, COUNT(*) FROM pak_entries GROUP BY package"
```

The tool emits one JSON object per row on stdout and diagnostics on stderr. It returns
0 for a successful query (including zero rows), 1 for a package or query
failure and 64 for invalid CLI arguments. All inputs open before the first row. Consumers must discard partial output on failure.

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

The adapter exposes one row per [PakTocEntry](../engine/include/Engine/Asset/pak.h).
Use `(package_id, slot)` to identify a row within an invocation. It rejects duplicate
slots in a file and repeated inputs, including filesystem aliases. Package IDs follow argument order, starting at 1.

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
| provider | TEXT | Direct-launch basename |

Reject offsets and sizes outside SQLite's signed 64-bit range with a
diagnostic. Summed sizes measure stored payload bytes only. They exclude
archive metadata and alignment and cannot predict resident GPU memory.

## Provider identity

The final column, `provider` (TEXT), is the direct-launch basename. The
[host](../app/src/PakLaunch.h) requires unique direct provider names.
Inspection keeps different files with the same basename separate so that
two versions of a release can be compared. Identify collisions among
nonempty packages with this query.

```sql
SELECT provider, COUNT(DISTINCT package_id) AS files
FROM pak_entries
GROUP BY provider
HAVING COUNT(DISTINCT package_id) > 1;
```

An empty package occupies an input ordinal and contributes no rows.
The adapter lists all wire kinds, including MapManifest, MapTile,
Identity and CandidateNotes. It never decodes `#ids`, evaluates the
compiled game catalog, resolves a scene or mounts a provider. Use the
host's deployment checks to determine whether a release can launch.

## Query and verification boundaries

[PakReader::OpenFile](../engine/src/Asset/pak.cpp) validates each directory.
Treat inputs as immutable until the process exits. Each SQLite cursor scans
`Entries()` independently. Neither filtering nor projection fetches payloads.
Check stored page CRCs separately with
`python tools/pak_browser.py --cli-validate world.pak`.

The private in-memory connection exposes an eponymous read-only virtual
table. Use a single SELECT (including WITH or SQLite's VALUES form) with
no bind parameters. The authorizer permits only query operations, reads
of `pak_entries` and the functions listed in
[Authorize](../tools/sql/query.cpp). These include common aggregates,
string operations and ranking functions. Extension loading is disabled.
Give result columns distinct names and use `hex()` for binary expressions.
JSON output requires valid UTF-8 and finite numbers.

Use trusted local inputs and queries. Scans, joins and recursive CTEs have
no execution budget. This is a local inspection tool. Shared build history,
manifest resolution and remote SQL access remain out of scope.
