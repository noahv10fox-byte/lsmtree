#ifndef LSM_TREE_H
#define LSM_TREE_H

#include <stddef.h>
#include <stdint.h>

#define LSM_NUM_LEVELS 3
#define LSM_OPEN_NOSYNC 1u

typedef struct lsm_store lsm_store_t;

typedef struct {
    uint64_t puts;
    uint64_t deletes;
    uint64_t gets;
    uint64_t hits;
    uint64_t misses;
    uint64_t flushes;
    uint64_t compactions;
    uint64_t sst_lookups;
    uint64_t bloom_filtered;
    uint64_t wal_bytes;
    uint64_t sst_files[LSM_NUM_LEVELS];
    uint64_t mem_entries;
} lsm_stats_t;

typedef struct {
    uint64_t inserts;
    double seconds;
} lsm_bench_result_t;

typedef int (*lsm_scan_cb)(void *ctx, const char *key, const void *value, size_t vlen);

lsm_store_t *lsm_open(const char *dir, size_t memtable_limit);
lsm_store_t *lsm_open_ex(const char *dir, size_t memtable_limit, unsigned flags);
void lsm_close(lsm_store_t *s);

int lsm_put(lsm_store_t *s, const char *key, const void *value, size_t vlen);
int lsm_delete(lsm_store_t *s, const char *key);
/* Returns 1 when found, 0 when missing, -1 on error. */
int lsm_get(lsm_store_t *s, const char *key, void **value, size_t *vlen);
int lsm_compact(lsm_store_t *s);
int lsm_scan(lsm_store_t *s, const char *prefix, lsm_scan_cb cb, void *ctx);
int lsm_verify(lsm_store_t *s);
int lsm_stats(lsm_store_t *s, lsm_stats_t *out);
int lsm_corrupt_files(lsm_store_t *s);
int lsm_benchmark(lsm_store_t *s, uint64_t n, lsm_bench_result_t *out);
void lsm_free_value(void *value);

#endif
