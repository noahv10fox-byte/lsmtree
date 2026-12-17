#include "lsm_internal.h"

#include <stdlib.h>
#include <string.h>

void mt_init(memtable_t *m) {
    memset(m, 0, sizeof(*m));
}

static void mt_free_entry(mt_entry_t *e) {
    free(e->key);
    free(e->val);
    e->key = NULL;
    e->val = NULL;
}

void mt_free(memtable_t *m) {
    for (size_t i = 0; i < m->n; i++) mt_free_entry(&m->entries[i]);
    free(m->entries);
    free(m->buckets);
    memset(m, 0, sizeof(*m));
}

void mt_clear(memtable_t *m) {
    for (size_t i = 0; i < m->n; i++) mt_free_entry(&m->entries[i]);
    m->n = 0;
    if (m->buckets) memset(m->buckets, 0xff, m->nbuckets * sizeof(int32_t));
}

static int mt_rehash(memtable_t *m, size_t nbuckets) {
    int32_t *b = malloc(nbuckets * sizeof(int32_t));
    if (!b) return -1;
    memset(b, 0xff, nbuckets * sizeof(int32_t));
    for (size_t i = 0; i < m->n; i++) {
        size_t slot = (size_t)(m->entries[i].hash & (nbuckets - 1));
        m->entries[i].next = b[slot];
        b[slot] = (int32_t)i;
    }
    free(m->buckets);
    m->buckets = b;
    m->nbuckets = nbuckets;
    return 0;
}

static int mt_find(const memtable_t *m, const char *key, uint32_t klen, uint64_t hash) {
    if (m->nbuckets == 0) return -1;
    int32_t i = m->buckets[hash & (m->nbuckets - 1)];
    while (i >= 0) {
        const mt_entry_t *e = &m->entries[i];
        if (e->hash == hash && e->klen == klen && memcmp(e->key, key, klen) == 0) return i;
        i = e->next;
    }
    return -1;
}

int mt_put(memtable_t *m, const char *key, uint32_t klen, const unsigned char *val,
           uint32_t vlen, int deleted) {
    uint64_t hash = lsm_fnv1a(key, klen);
    int idx = mt_find(m, key, klen, hash);
    if (idx >= 0) {
        mt_entry_t *e = &m->entries[idx];
        unsigned char *nv = NULL;
        if (!deleted && vlen) {
            nv = malloc(vlen);
            if (!nv) return -1;
            memcpy(nv, val, vlen);
        }
        free(e->val);
        e->val = nv;
        e->vlen = deleted ? 0 : vlen;
        e->deleted = deleted ? 1 : 0;
        return 0;
    }
    if (m->nbuckets == 0) {
        if (mt_rehash(m, 64) != 0) return -1;
    } else if (m->n + 1 > m->nbuckets * 2) {
        if (mt_rehash(m, m->nbuckets * 2) != 0) return -1;
    }
    if (m->n == m->cap) {
        size_t cap = m->cap ? m->cap * 2 : 64;
        mt_entry_t *ne = realloc(m->entries, cap * sizeof(*ne));
        if (!ne) return -1;
        m->entries = ne;
        m->cap = cap;
    }
    mt_entry_t *e = &m->entries[m->n];
    e->key = malloc(klen);
    e->val = NULL;
    if (!e->key) return -1;
    memcpy(e->key, key, klen);
    if (!deleted && vlen) {
        e->val = malloc(vlen);
        if (!e->val) {
            free(e->key);
            return -1;
        }
        memcpy(e->val, val, vlen);
    }
    e->klen = klen;
    e->vlen = deleted ? 0 : vlen;
    e->deleted = deleted ? 1 : 0;
    e->hash = hash;
    size_t slot = (size_t)(hash & (m->nbuckets - 1));
    e->next = m->buckets[slot];
    m->buckets[slot] = (int32_t)m->n;
    m->n++;
    return 0;
}

int mt_get(const memtable_t *m, const char *key, uint32_t klen, unsigned char **val,
           uint32_t *vlen, int *deleted) {
    uint64_t hash = lsm_fnv1a(key, klen);
    int idx = mt_find(m, key, klen, hash);
    if (idx < 0) return 0;
    const mt_entry_t *e = &m->entries[idx];
    if (e->deleted) {
        *deleted = 1;
        *val = NULL;
        *vlen = 0;
        return 1;
    }
    unsigned char *v = malloc(e->vlen ? e->vlen : 1);
    if (!v) return -1;
    if (e->vlen) memcpy(v, e->val, e->vlen);
    *val = v;
    *vlen = e->vlen;
    *deleted = 0;
    return 1;
}

static int mt_ptr_cmp(const void *a, const void *b) {
    const mt_entry_t *x = *(const mt_entry_t *const *)a;
    const mt_entry_t *y = *(const mt_entry_t *const *)b;
    return lsm_key_cmp(x->key, x->klen, y->key, y->klen);
}

mt_entry_t **mt_sorted(const memtable_t *m) {
    if (m->n == 0) return NULL;
    mt_entry_t **arr = malloc(m->n * sizeof(*arr));
    if (!arr) return NULL;
    for (size_t i = 0; i < m->n; i++) arr[i] = &m->entries[i];
    qsort(arr, m->n, sizeof(*arr), mt_ptr_cmp);
    return arr;
}
