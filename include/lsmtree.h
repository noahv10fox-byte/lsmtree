#ifndef LSM_TREE_H
#define LSM_TREE_H

#include <stddef.h>
#include <stdint.h>

typedef struct lsm_store lsm_store_t;

lsm_store_t *lsm_open(const char *dir, size_t memtable_limit);
void lsm_close(lsm_store_t *s);
int lsm_put(lsm_store_t *s, const char *key, const void *value, size_t vlen);
int lsm_get(lsm_store_t *s, const char *key, void **value, size_t *vlen);
int lsm_delete(lsm_store_t *s, const char *key);
int lsm_compact(lsm_store_t *s);
int lsm_recover(lsm_store_t *s);

typedef struct {
    uint64_t inserts;
    double seconds;
} lsm_bench_result_t;

int lsm_benchmark(lsm_store_t *s, uint64_t n, lsm_bench_result_t *out);

#endif