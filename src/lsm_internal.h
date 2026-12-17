#ifndef LSM_INTERNAL_H
#define LSM_INTERNAL_H

#include "lsmtree.h"

#include <stddef.h>
#include <stdint.h>

/* ---------- little-endian helpers ---------- */
static inline void put_u32(unsigned char *p, uint32_t v) {
    p[0] = (unsigned char)(v);
    p[1] = (unsigned char)(v >> 8);
    p[2] = (unsigned char)(v >> 16);
    p[3] = (unsigned char)(v >> 24);
}
static inline uint32_t get_u32(const unsigned char *p) {
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) |
           ((uint32_t)p[3] << 24);
}
static inline void put_u64(unsigned char *p, uint64_t v) {
    put_u32(p, (uint32_t)v);
    put_u32(p + 4, (uint32_t)(v >> 32));
}
static inline uint64_t get_u64(const unsigned char *p) {
    return (uint64_t)get_u32(p) | ((uint64_t)get_u32(p + 4) << 32);
}

/* ---------- util ---------- */
uint32_t lsm_crc32(const void *data, size_t n);
uint64_t lsm_fnv1a(const void *data, size_t n);
uint64_t lsm_mix64(uint64_t x);
int lsm_ensure_dir(const char *path);
int lsm_write_all(int fd, const void *buf, size_t n);
int lsm_read_all(const char *path, unsigned char **out, size_t *len, size_t max_len);
int lsm_fsync_dir(const char *dir);
int lsm_key_cmp(const char *a, uint32_t alen, const char *b, uint32_t blen);

/* ---------- bloom filter (7 probes, double hashing) ---------- */
#define LSM_BLOOM_PROBES 7u

typedef struct {
    unsigned char *bits;
    size_t nbytes;
    size_t nbits;
    uint32_t probes;
} bloom_t;

size_t bloom_size_for(uint64_t nkeys);
void bloom_build(bloom_t *b, uint64_t nkeys);
void bloom_free(bloom_t *b);
void bloom_add(bloom_t *b, const char *key, uint32_t klen);
/* Returns 1 when the key may be present, 0 when it is definitely absent. */
int bloom_maybe(const bloom_t *b, const char *key, uint32_t klen);

/* ---------- WAL ---------- */
#define WAL_TYPE_PUT 1u
#define WAL_TYPE_DELETE 2u

typedef struct {
    int fd;
    char *path;
    int sync;
} wal_t;

typedef int (*wal_replay_cb)(void *ctx, uint8_t type, const char *key, uint32_t klen,
                             const unsigned char *val, uint32_t vlen);

int wal_open(wal_t *w, const char *path, int sync);
void wal_close(wal_t *w);
int wal_append(wal_t *w, uint8_t type, const char *key, uint32_t klen,
               const unsigned char *val, uint32_t vlen);
int wal_replay(wal_t *w, wal_replay_cb cb, void *ctx, uint64_t *good_end, int *truncated);
int wal_reset(wal_t *w);

/* ---------- memtable ---------- */
typedef struct {
    char *key;
    uint32_t klen;
    unsigned char *val;
    uint32_t vlen;
    uint8_t deleted;
    uint64_t hash;
    int32_t next;
} mt_entry_t;

typedef struct {
    mt_entry_t *entries;
    size_t n, cap;
    int32_t *buckets;
    size_t nbuckets;
} memtable_t;

void mt_init(memtable_t *m);
void mt_free(memtable_t *m);
void mt_clear(memtable_t *m);
int mt_put(memtable_t *m, const char *key, uint32_t klen, const unsigned char *val,
           uint32_t vlen, int deleted);
int mt_get(const memtable_t *m, const char *key, uint32_t klen, unsigned char **val,
           uint32_t *vlen, int *deleted);
/* Returns a malloc'd array of entry pointers sorted by key. Caller frees the array. */
mt_entry_t **mt_sorted(const memtable_t *m);

/* ---------- SSTable ---------- */
typedef struct {
    char *key;
    uint32_t klen;
    unsigned char *val;
    uint32_t vlen;
    uint8_t deleted;
} sst_item_t;

typedef struct {
    char *key;
    uint32_t klen;
    uint64_t off;
} sst_index_entry_t;

typedef struct {
    char *path;
    int level;
    uint64_t id;
    uint64_t count;
    uint64_t file_size;
    uint64_t data_off;
    uint32_t stride;
    bloom_t bloom;
    sst_index_entry_t *index;
    size_t nindex;
} sst_t;

typedef int (*sst_iter_cb)(void *ctx, const sst_item_t *item);

int sst_write(const char *path, int level, const sst_item_t *items, size_t n, sst_t *out);
int sst_load(const char *path, sst_t *out);
void sst_free(sst_t *t);
int sst_get(const sst_t *t, const char *key, uint32_t klen, unsigned char **val,
            uint32_t *vlen, int *deleted);
int sst_iterate(const sst_t *t, sst_iter_cb cb, void *ctx);
int sst_verify(const char *path);

#endif
