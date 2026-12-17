# lsmtree

A small LSM-tree storage engine written in C.

## Features

- Write-ahead log with crash recovery
- Memtable and on-disk SSTables
- Bloom filters
- Background compaction
- Simple benchmark tool

## Build

```
make
```

## Test

```
./test_lsm
```

## Limits

- Single process, no concurrency control
- No replication or networking
- Keys and values are fixed-size buffers

## Showcase

```
$ ./test_lsm
lsmtree tests passed
```
