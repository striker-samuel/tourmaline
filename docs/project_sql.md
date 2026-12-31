# Inspect a project with SQL

`project_sql` reads [WorldPages](world_pages_cli.md) data and local project
metadata. It works before the first cook. To inspect stored archive bytes
instead, use [pak_sql](pak_sql_proposal.md). Both commands share the same
query runner and JSON Lines format.

Build from a configured top-level checkout with WorldPages support
(OpenSSL Crypto on non-Windows systems).

```sh
cmake --build build --target project_sql WorldPages
ctest --test-dir build -R '^project_sql_tests$' --output-on-failure
```

Supply one or more sources, once each, and a single query.

| Option | Data selected |
| --- | --- |
| `--workspace FILE` | Locally available working pages, including unsent edits |
| `--ledger FILE` | Published pages at the head observed at startup |
| `--at REV` | Pin the ledger to a published revision. Zero means the empty world |
| `--region X0 Z0 X1 Z1` | Inclusive signed page coordinates for both page sources |
| `--project ROOT` | Current project.tourproj identity, .tourmaline/assets.db and optional cache.db |

## Compare working and published pages

```sh
project_sql --workspace alice.leveldb --ledger history.db --at 7 --region -4 -4 3 3 --sql "
  SELECT w.x, w.z, w.snapshot AS local_base, w.node_count AS working,
         p.node_count AS published, p.generation AS published_generation
  FROM pages w LEFT JOIN pages p
    ON p.source='ledger' AND p.x=w.x AND p.z=w.z
  WHERE w.source='workspace' AND w.dirty=1
  ORDER BY w.x,w.z"
```

A missing workspace row means the page is unavailable offline. A published
removal keeps its generation and has zero nodes. A missing published row
means the coordinate had no version at that revision. Local dirtiness
compares working content with its own base, independently of `--at`.

## Find unresolved placements and inspect build outputs

```sh
project_sql --workspace alice.leveldb --project . --sql "
  SELECT n.x,n.z,n.name,n.asset,c.symbol,c.active
  FROM nodes n LEFT JOIN assets a ON a.guid=n.asset
  LEFT JOIN content_ids c ON c.guid=n.asset
  WHERE n.asset<>'' AND (a.guid IS NULL OR c.guid IS NULL OR c.active=0)
  ORDER BY n.x,n.z,n.id"

project_sql --project . --sql "
  SELECT a.path,b.klass,b.uri,b.size,b.hash
  FROM assets a JOIN artifacts b ON b.uuid=a.guid
  ORDER BY b.size DESC,b.uri LIMIT 20"
```

## Tables and consistency

| Table | Columns |
| --- | --- |
| sources | source, project, level, world (unsigned decimal text), workspace, revision |
| pages | source, x, z, snapshot, generation, changed_at, base_digest, dirty, node_count |
| nodes | source, x, z, id, parent, asset, name, pos_x, pos_y, pos_z |
| assets | guid, path, kind, size, mtime |
| content_ids | guid, id, symbol, kind, path, active |
| artifacts | uuid, klass, uri, hash, pak, offset, size, created |

Join pages to nodes on all of `(source,x,z)`. Source is `ledger` or
`workspace` for page data. Generation, changed_at and digest refer to the
published version or the local base. Node positions retain the authored
parent-relative convention for children. An empty asset means a transform.

The project GUID must agree across sources. Both page sources must also
agree on Level and WorldId. Current registry and cache reads have independent
snapshots. They do not reconstruct historical builds. Inactive content IDs
survive source removal. Cache rows represent current outputs keyed by class
and URI. No cache file means an empty artifacts table.

The adapter opens inputs read-only. It uses repository manifests and verified
ranges for published pages, and rejects concurrent workspace edits detected
during collection. It copies selected rows into a private in-memory database
before executing SQL. Credentials, private shelves and receipts stay outside
the query connection. Use `--region` to limit memory use and stay within the
65,536-page ledger scan limit. SQL WHERE and LIMIT run after collection.

Use trusted local inputs and queries. The [shared runner](../tools/sql/query.cpp)
accepts a single read-only SELECT including CTEs with a restricted function
list. Use distinct result names. Exit status 0 includes zero rows, 64 signals
bad arguments and 1 signals a source or query error. Discard partial output
on failure. Diagnostics go to stderr.
