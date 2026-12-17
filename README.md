# Persistent C++ key-value storage engine

A dependency-free C++17 LSM storage library with durable writes, MVCC snapshots,
atomic batches, background flush/compaction, Bloom filters, a bounded block cache,
sparse indexes, ordered scans, group commit, live backups, and metrics.
Keys and values are arbitrary byte strings, including empty strings and NULs.

## Build and run

```sh
cmake -S . -B build -DCMAKE_BUILD_TYPE=Release
cmake --build build --config Release
ctest --test-dir build -C Release --output-on-failure
```

With MinGW on Windows, add `-G "MinGW Makefiles"` to the configure command and
put the MinGW compiler and `mingw32-make` on PATH. Run `build/kv_demo` for a small
example. Multi-configuration generators put executables in `build/Release`.

## Interactive command line

After building, start the local database shell:

```sh
./build/kv_cli my-database
```

The directory is created if needed. Reopen the same directory to access saved
data. Omitting the argument uses `kv-data` in the current working directory.
For a multi-configuration build, use `build/Release/kv_cli.exe`.

```text
kv> SET name "Ankit Kumar"
OK
kv> GET name
"Ankit Kumar"
kv> EXISTS name
1
kv> SCAN
"name" => "Ankit Kumar"
kv> DEL name
1
kv> GET name
(nil)
kv> EXIT
```

Commands are case-insensitive; keys and values are case-sensitive. `SET` and
`DEL` are durable when they return successfully. Single/double quotes support
spaces and empty strings. Supported escapes are `\n`, `\r`, `\t`, `\0`, `\\`,
`\"`, `\'`, and backslash followed by a space. Malformed input is rejected
before executing a command. `GET` and `SCAN` quote and escape their output.

`HELP` lists commands. `SCAN [begin [end]]` streams a sorted half-open range.
`PREFIX prefix [limit]` lists keys that start with the given bytes in sorted
order. For example, `PREFIX "user:" 10` returns up to 10 matches. The optional
limit must be a positive integer, and an empty prefix matches every key.
`FLUSH` checkpoints data, and `COMPACT` merges
disk tables; neither command clears the database. `EXIT`, `QUIT`, or end-of-input
closes the shell. Storage errors exit with a nonzero status; command syntax
errors print `ERR` and allow another command.

You can also pipe commands; redirected sessions omit the banner and prompt:

```sh
printf 'SET language C++17\nGET language\nEXIT\n' | ./build/kv_cli my-database
```

This is a local shell using the library API, not a Redis network server; it does
not accept `redis-cli` connections. Only one process may open a database directory
at a time. `kv_cli_tests` checks command handling, escaping, and persistence across
separate shell processes.

## Source layout

The public API stays in `include/kv/store.hpp`. Implementation headers are private
to `src/detail/`; each module compiles separately:

| Source | Responsibility |
|---|---|
| `src/store.cpp` | Public Store API, snapshot handles, and metrics |
| `src/engine.cpp` | Startup/recovery, lifetime, and snapshot tracking |
| `src/write.cpp` | Writer queue, atomic batches, group commit, and WAL checkpointing |
| `src/read.cpp` | Point/range reads and the LRU block cache |
| `src/background.cpp` | Background flush and compaction coordination |
| `src/backup.cpp` | Consistent backup and restore |
| `src/iterator.cpp` | Materialized iterator navigation |
| `src/file.cpp` | Platform file I/O, syncing, atomic publication, and directory locks |
| `src/codec.cpp` | Binary encoding, checksums, and WAL batch decoding |
| `src/bloom.cpp` | Bloom filter hashing and membership checks |
| `src/sstable.cpp` | SSTable construction, validation, sparse indexes, and block reads |
| `src/manifest.cpp` | Manifest encoding, validation, and publication |

`src/detail/engine.hpp` declares the shared private engine state and operation
methods. The modules preserve one locking protocol and the existing disk formats.

## API examples

```cpp
#include "kv/store.hpp"

kv::Options options;
options.memtable_bytes = 4 * 1024 * 1024;
options.cache_bytes = 8 * 1024 * 1024;
kv::Store db("my-database", options);

db.put("user:100", "Ada");
auto snapshot = db.snapshot();
db.write_batch({
    kv::Mutation::put("user:100", "Grace"),
    kv::Mutation::put("user:101", "Linus"),
    kv::Mutation::erase("user:102")
});
auto current = db.get("user:100");           // optional<string>{"Grace"}
auto old = db.get("user:100", snapshot);     // optional<string>{"Ada"}

for (const auto& [key, value] : db.scan("user:100", "user:200")) {
    // Sorted, half-open range [user:100, user:200).
}
db.scan_each("user:100", "user:200", [](std::string_view key, std::string_view value) {
    // Process the row here. Return false to stop early.
    return true;
});
auto it = db.iterator(snapshot);
it.seek("user:100");
if (it.valid()) { auto value = it.value(); it.next(); }

db.flush();                                // Wait for a durable checkpoint.
db.compact();                              // Flush, then wait for full compaction.
db.backup("backup-001");                    // Destination must not exist.
kv::Store::restore("backup-001", "restored");
auto stats = db.metrics();
```

`scan()` accepts an optional upper bound; omit it to scan through the end.
`scan(begin, end, snapshot)` reads historical data. Scans and iterators materialize
their results into owned memory; they are consistent and remain usable after
the Store is closed. `scan_each()` streams the same consistent range, optionally
at a snapshot. It captures the active rows and pins the frozen MemTable and table
files before releasing the mutex. Callback views last for the duration of the
call to the visitor. `Iterator` also exposes `begin()`/`end()` for range loops.
Calling `key()` or `value()` on an exhausted iterator throws.

`scan_prefix(prefix, visitor)` and `scan_prefix(prefix, snapshot, visitor)`
stream keys with a matching byte prefix. Prefixes can contain any byte,
including NUL. Return false from the visitor to stop early.

Use `write_batch_if_unchanged(snapshot, mutations)` for optimistic
read-modify-write. Read through the snapshot, compute the mutations, and submit
them with that snapshot. A commit anywhere in the Store since the snapshot
causes the call to return false. Retry from a fresh snapshot if appropriate.

## Durability and recovery

Every mutation receives an increasing 64-bit sequence. A single write uses a
checksummed WAL record; a batch uses one outer length-delimited, checksummed
envelope containing all its mutations. Repeated keys in a batch are applied in
order. Readers cannot observe a batch halfway through, and recovery either
replays the entire envelope or discards an incomplete trailing envelope. The
payload limit is 64 MiB per single record or complete batch, including framing.

Concurrent writers queue briefly and share a WAL sync. Each request retains its
own atomic envelope. Successful calls return only after `_commit` on Windows or
`fsync` on POSIX, followed by in-memory publication. A failed or interrupted call
may have committed; applications must account for that ambiguity. Conditional
batches check the snapshot sequence in commit order, including earlier requests
in the same WAL sync group.

The worker freezes the active MemTable and writes an immutable SSTable outside
the main mutex. Writes proceed into a new active MemTable. If that fills before
the worker finishes, writers wait to limit the backlog. SSTables are sorted by
key and descending sequence, with a record count and per-record CRC32 checksums.

Publication order is:

1. Write and sync the temporary SSTable, then atomically rename it.
2. Write and sync a checksummed manifest listing the complete live table set and
   durable checkpoint sequence, then atomically replace `MANIFEST`.
3. Replace the WAL atomically with a synced file containing only active versions
   newer than the checkpoint.

The WAL rewrite holds the mutex; large active MemTables can briefly stall calls.
Old WAL records left after a crash are skipped using the manifest checkpoint.
Unpublished temporary files are ignored; unreferenced SSTables are reclaimed on
reopen. Published tables missing from disk or with invalid checksums cause opening
to fail. The checkpoint survives even when compaction removes every table.

Existing v1 stores without a manifest are adopted on first open. Do not remove a
manifest from a newer store: it is authoritative, especially after compaction.
New atomic WAL batches are not readable by the original implementation.

POSIX publication syncs the containing directory. Windows file publication uses
`MoveFileExW` with `MOVEFILE_WRITE_THROUGH`. Guarantees require a local filesystem
and device that honor sync and atomic rename. Checksums detect accidental payload
corruption, not adversarial tampering or every form of damaged framing. Incomplete
final WAL records are treated as torn writes. Do not modify database files externally.

## Compaction and snapshots

Once the configured table count is reached, automatic compaction selects the
smallest contiguous run by total bytes. The run contains half the trigger count,
with a minimum of two tables. Explicit `compact()` merges all live tables.
Both stream sorted records, retaining a record per input in the merge queue and
building the sparse index and Bloom filter for the replacement table. The
worker gives due compaction a turn after at most one additional flush. One
manifest update publishes the new table set before the old files are retired.
Reads, scans, and backups pin their source tables until finished.

Snapshots register a shared sequence pin. Copies share that pin; releasing the
last copy unpins it. Compaction retains all versions newer than the oldest live
snapshot plus the newest version at or below that sequence. With full table
coverage, obsolete tombstones and their older values can be removed. An old
snapshot can therefore delay reclamation. Snapshots belong to one open Store
instance and cannot be used with another instance or after reopening.

## Read optimizations and metrics

Point reads check active/frozen MemTables, then SSTables newest first. Per-table
Bloom filters skip definite misses. A sparse index stores the first key and file
boundaries of each block, rather than an entry for every key/version. Blocks never
split a key's version history, so a hot key can exceed the target block size.

An LRU cache stores decoded blocks within an approximate accounted byte budget.
Oversized blocks bypass the cache. Cache misses decode blocks sequentially
outside the main mutex. The default open validates every record and rebuilds
indexes and Bloom filters, so startup remains linear in live table data. Set
`verify_tables_on_open = false` to cache this metadata in checksummed `.idx`
files and reuse it on subsequent opens. Missing or invalid cache files trigger
full validation and an index rebuild. On fast opens, record checksums are
checked as records are read. Backups contain the underlying data files and
rebuild cached indexes when opened with the fast-open option.

`metrics()` exposes per-open-instance counters for mutations, batches, reads,
scans, WAL syncs/bytes, grouped requests, point-read cache hits/misses, disk block reads, Bloom
skips, flushes, compactions, reclaimed versions, and cumulative successful point
read/write latency. Gauges include sequence/checkpoint, active snapshots, live
SSTable bytes/count, sparse index entries, Bloom bytes, cache bytes, and MemTable
bytes. Retired files pinned by a backup are excluded from live SSTable gauges.

| Option | Default | Meaning |
|---|---:|---|
| `memtable_bytes` | 4 MiB | Approximate encoded bytes before background freeze |
| `block_bytes` | 16 KiB | Target sparse-index/cache block size |
| `cache_bytes` | 8 MiB | Accounted decoded block budget; zero disables caching |
| `bloom_bits_per_key` | 10 | Filter size, seven hash probes; zero disables filters |
| `compaction_table_trigger` | 8 | Automatic partial merge threshold; zero disables, one is invalid |
| `group_commit_delay_us` | 200 | Collection interval; OS scheduling can extend it; zero removes deliberate wait |
| `fault_injector` | empty | Thread-safe test callback for named failure/crash points |
| `verify_tables_on_open` | true | Validate all table records on open; false enables reusable sparse index and Bloom filter caches |

## Backup and restore

`backup(destination)` flushes through the writes visible at its start, captures a
consistent checkpoint, and copies its pinned tables while later writes and
compactions continue. It writes a manifest and empty WAL into a sibling staging
directory, then renames that completed directory into place. The backup can be
opened directly or copied with `Store::restore`. Existing destinations are rejected.
The destination parent must exist. Use a separate destination outside the database.

Failed backups can leave `<destination>.backup-tmp` for inspection; remove or
rename that incomplete directory before retrying the same destination. Restore
validates and exclusively opens its source and requires an existing manifest.
Backups capture data, not runtime options, metrics, or live snapshot handles.

## Tests and benchmarks

`kv_tests` covers CRUD, binary data, historical reads, exclusive ownership,
reopening, process exit without destructors, all final-record truncation boundaries,
randomized reference-model comparison, and concurrent access.

`kv_advanced_tests` covers reclamation with pinned/released snapshots, tombstone
removal with an empty table set, ordered scans/iterators, every partial batch
boundary, sparse indexes, cache eviction, Bloom filtering, group commit/failure
notification, foreground progress during background IO, automatic compaction,
backups overlapping compaction, restore, v1 adoption, orphan rejection, manifest
corruption, and disabled optimizations. Child processes exit at 15 named WAL,
flush, manifest, and compaction boundaries. Exception injection simulates disk-full
and sync failures. These are process/file fault simulations, not power-loss tests
or a real full-disk test.

Run the benchmark with operation and writer-thread counts:

```sh
./build/kv_bench 10000 4
```

Optional third and fourth arguments set cache bytes and Bloom bits per key:

```sh
TMPDIR=/var/tmp ./build/kv_bench 100000 4 33554432 10
```

Use a disk-backed temporary directory for durable-storage measurements; some Linux
systems mount `/tmp` as RAM-backed tmpfs. Reads use a fixed-seed shuffled key order,
and both point reads and scans validate returned values. Each read phase reports
its own cache, block-read, and Bloom-filter counters. Missing keys are interspersed
within the populated key range.

It uses a unique temporary database and reports durable write/read throughput,
p50/p95/p99 operation latency, scan/compaction time, live disk usage, WAL syncs,
grouping, cache activity, and Bloom skips. Its first read pass starts with an empty
application cache; it does not clear the OS page cache. Successful runs remove
their temporary database. Compare Release builds on the same filesystem/device;
these numbers are not a general storage performance claim. Recorded measurements
and their conditions are in [benchmarks/RESULTS.md](benchmarks/RESULTS.md).

## Remaining boundaries

This embedded engine opens each database directory in one process. It has one
background worker and uses a mutex for in-memory state and WAL publication.
Durable writes wait for a WAL sync. Explicit full compaction rewrites surviving
records, and long-lived snapshots can delay reclamation. `scan()` and
`iterator()` still retain their results in memory. The project has no network
server, replication, or compression. Memory gauges approximate allocator
overhead.

Write/flush/compaction IO failures poison the instance and propagate to waiters;
close and reopen before further use. Backup-copy failures leave the source usable.
Destruction joins the worker and closes files; remaining active data is recovered
from the synced WAL. Stop all application calls before destroying the Store.
