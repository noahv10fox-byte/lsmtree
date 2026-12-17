# lsmtree

An LSM-tree key/value storage engine written in C11. It keeps writes in a
write-ahead log and a hash-indexed memtable, flushes sorted tables with a
per-table Bloom filter and sparse index, and merges tables with leveled
compaction.

## Features

- Write-ahead log with CRC32 on every record. A torn tail is truncated during
  recovery; valid records before it are kept.
- Memtable with an open hash index (O(1) point lookups, newest value wins).
- Immutable SSTables (`LSMSST02`) with:
  - 10 bits per key Bloom filter and 7 probes (double hashing), stored in the
    file and checked before any disk read,
  - sparse index (one key every 8 records) with binary search,
  - CRC32 over the whole table; corruption is detected when the table is loaded.
- Leveled compaction: L0 holds up to 4 files, larger levels are merged when
  they grow past `8 x memtable_limit` entries. Tombstones are dropped only at
  the bottom level.
- Corrupt SSTables are renamed to `*.corrupt` and counted, so one bad file does
  not stop the store from opening.
- Prefix scan, offline verify, stats, and a benchmark command.

## Layout

```
include/lsmtree.h     public API
src/util.c            CRC32, FNV-1a, directory and file helpers
src/bloom.c           Bloom filter (7 probes, double hashing)
src/wal.c             write-ahead log append and replay
src/memtable.c        hash-indexed memtable
src/sst.c             SSTable writer, validated loader, point lookup, iterator
src/store.c           open/close, flush, leveled compaction, scan, stats
src/main.c            command line tool
tests/test_lsmtree.c  unit tests
tests/test_fuzz.c     mutation fuzzer for SSTable and WAL parsers
tests/integration.sh  CLI integration tests
```

## Build and test

```
make            # build ./lsmtree
make test       # unit tests + CLI integration tests
make ASAN=1 test fuzz   # ASan + UBSan run of all tests and the fuzzer
make bench      # benchmark, 50k entries, no fsync
```

CI runs `make test` and `make ASAN=1 test fuzz` on pushes to `main` and on
`v*` tags.

## Usage

```
lsmtree <dir> put <key> <value>
lsmtree <dir> get <key>
lsmtree <dir> delete <key>
lsmtree <dir> scan [prefix]
lsmtree <dir> compact
lsmtree <dir> stats
lsmtree <dir> verify
lsmtree <dir> bench <n> [--nosync]
```

Key names are C strings (no NUL byte, 1 byte to 1 MiB). Values are arbitrary
byte strings up to 64 MiB.

## Showcase

The CLI stores, finds, scans, compacts and verifies real data, and detects a
damaged SSTable:

```
$ ./lsmtree /tmp/db put beta two
$ ./lsmtree /tmp/db put gamma three
$ ./lsmtree /tmp/db get beta
two
$ ./lsmtree /tmp/db scan
beta	two
gamma	three
$ ./lsmtree /tmp/db compact
$ ./lsmtree /tmp/db verify
verify ok: corrupt_files=0
```

After 600 keys are written and the store is reopened:

```
$ ./lsmtree /tmp/bulk stats
puts=600 deletes=0 gets=1 hits=1 misses=0
flushes=29 compactions=10 sst_lookups=1 bloom_filtered=0
sst_files=0/0/1 mem_entries=0 wal_bytes=0
```

Mutation fuzzing under AddressSanitizer and UndefinedBehaviorSanitizer:

```
$ make ASAN=1 fuzz
./build-asan/test_fuzz
lsmtree fuzz passed: 150 iterations, 150 opens, 150 corrupt files quarantined
```

Unit tests cover 6625 checks: arguments and error paths, CRUD, overwrite and
delete ordering, Bloom filtering, leveled compaction, tombstone removal,
prefix scan, binary values, crash recovery from a copied WAL, torn and
bad-CRC WAL tails, corrupt and garbage SSTables, and a 4000-operation random
model test against an in-memory reference.

## Benchmark

Measured with `make bench` (`./lsmtree /tmp/lsmtree-bench bench 50000 --nosync`)
on a shared 2 vCPU Linux VM, gcc 13.3, `-O2`, memtable limit 1024 entries,
~64-byte values, no fsync per write:

```
puts=50000 put_seconds=0.8859 put_ops_per_sec=56442
gets=50000 found=50000 get_seconds=0.3662 get_ops_per_sec=136538
misses=50000 miss_seconds=0.0239 miss_ops_per_sec=2093718
flushes=48 compactions=13 sst_lookups=52786 bloom_filtered=428575
sst_files=3/1/1 disk_bytes=78016
```

About 428k of 500k Bloom checks on absent keys in the walk were skipped
without touching a table. The benchmark uses `--nosync`; a normal `put` fsyncs
the WAL on every call and is much slower.

## Limits

- One process at a time. There is no file lock, so two writers on the same
  directory can corrupt state.
- No transactions, no multi-key atomic batches, no snapshots or MVCC.
- Keys are NUL-terminated strings; binary keys are not supported.
- Compaction merges a whole level into one file. There is no key-range
  partitioning inside level 1 or level 2, so write amplification grows with
  the dataset size.
- Compaction runs synchronously on the writer thread. A large compaction
  blocks the calling `put`.
- The memtable hash index and compaction buffers are held in memory; a
  compaction needs enough RAM for the merged level.
- Bloom filters are rebuilt at flush time and validated on load. A silently
  corrupted table is quarantined, not repaired; lost data must be restored
  from a backup.
- The WAL is truncated at the first bad record, so records after a corrupted
  record are lost even if later bytes are valid.
- Durability is per `put` only when fsync is enabled. With `LSM_OPEN_NOSYNC`
  or `bench --nosync`, recent writes may be lost on a crash.
- File reads use one `pread` per record inside a sparse index bucket (at most
  8 records). Values are not checksummed individually beyond the table CRC.

## License

MIT. See `LICENSE`.
