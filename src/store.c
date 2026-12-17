#define _GNU_SOURCE
#include "lsm_internal.h"

#include <dirent.h>
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/time.h>
#include <unistd.h>

#define LSM_L0_TRIGGER 4u
#define LSM_MAX_KEY (1u << 20)
#define LSM_MAX_VAL (64u << 20)
#define RANK_PER_LEVEL 1000000000LL

struct lsm_store {
    char *dir;
    char *wal_path;
    char *sst_dir;
    size_t mem_limit;
    int sync_writes;
    memtable_t mem;
    wal_t wal;
    sst_t **ssts;
    size_t nsst, capsst;
    uint64_t next_file_id;
    lsm_stats_t stats;
    int corrupt_files;
};

/* ---------- merge helpers ---------- */
typedef struct {
    char *key;
    uint32_t klen;
    unsigned char *val;
    uint32_t vlen;
    uint8_t deleted;
    int64_t rank;
} mitem_t;

typedef struct {
    mitem_t *a;
    size_t n, cap;
} mlist_t;

static void ml_free(mlist_t *ml) {
    for (size_t i = 0; i < ml->n; i++) {
        free(ml->a[i].key);
        free(ml->a[i].val);
    }
    free(ml->a);
    memset(ml, 0, sizeof(*ml));
}

static int ml_push(mlist_t *ml, const char *key, uint32_t klen, const unsigned char *val,
                   uint32_t vlen, uint8_t deleted, int64_t rank) {
    if (ml->n == ml->cap) {
        size_t cap = ml->cap ? ml->cap * 2 : 256;
        mitem_t *na = realloc(ml->a, cap * sizeof(*na));
        if (!na) return -1;
        ml->a = na;
        ml->cap = cap;
    }
    mitem_t *m = &ml->a[ml->n];
    m->key = malloc(klen);
    if (!m->key) return -1;
    memcpy(m->key, key, klen);
    m->val = NULL;
    if (!deleted && vlen) {
        m->val = malloc(vlen);
        if (!m->val) {
            free(m->key);
            return -1;
        }
        memcpy(m->val, val, vlen);
    }
    m->klen = klen;
    m->vlen = deleted ? 0 : vlen;
    m->deleted = deleted;
    m->rank = rank;
    ml->n++;
    return 0;
}

static int mitem_cmp(const void *a, const void *b) {
    const mitem_t *x = a, *y = b;
    int c = lsm_key_cmp(x->key, x->klen, y->key, y->klen);
    if (c != 0) return c;
    if (x->rank < y->rank) return -1;
    if (x->rank > y->rank) return 1;
    return 0;
}

static void ml_sort_dedup(mlist_t *ml, int drop_tombstones) {
    if (ml->n > 1) qsort(ml->a, ml->n, sizeof(ml->a[0]), mitem_cmp);
    size_t out = 0;
    size_t i = 0;
    while (i < ml->n) {
        size_t j = i + 1;
        while (j < ml->n && lsm_key_cmp(ml->a[i].key, ml->a[i].klen, ml->a[j].key,
                                        ml->a[j].klen) == 0)
            j++;
        mitem_t *winner = &ml->a[j - 1];
        for (size_t k = i; k + 1 < j; k++) {
            free(ml->a[k].key);
            free(ml->a[k].val);
        }
        if (winner->deleted && drop_tombstones) {
            free(winner->key);
            free(winner->val);
        } else {
            ml->a[out++] = *winner;
        }
        i = j;
    }
    ml->n = out;
}

/* ---------- sstable list ---------- */
static int store_insert_sst(lsm_store_t *s, sst_t *t) {
    if (s->nsst == s->capsst) {
        size_t cap = s->capsst ? s->capsst * 2 : 8;
        sst_t **na = realloc(s->ssts, cap * sizeof(*na));
        if (!na) return -1;
        s->ssts = na;
        s->capsst = cap;
    }
    size_t pos = s->nsst;
    while (pos > 0) {
        sst_t *p = s->ssts[pos - 1];
        if (p->level < t->level || (p->level == t->level && p->id <= t->id)) break;
        s->ssts[pos] = s->ssts[pos - 1];
        pos--;
    }
    s->ssts[pos] = t;
    s->nsst++;
    return 0;
}

static uint64_t count_level(const lsm_store_t *s, int level) {
    uint64_t n = 0;
    for (size_t i = 0; i < s->nsst; i++)
        if (s->ssts[i]->level == level) n++;
    return n;
}

static uint64_t entries_level(const lsm_store_t *s, int level) {
    uint64_t n = 0;
    for (size_t i = 0; i < s->nsst; i++)
        if (s->ssts[i]->level == level) n += s->ssts[i]->count;
    return n;
}

struct collect_ctx {
    mlist_t *ml;
    int64_t rank;
};

static int collect_sst_cb(void *ctx, const sst_item_t *it) {
    struct collect_ctx *c = ctx;
    return ml_push(c->ml, it->key, it->klen, it->val, it->vlen, it->deleted, c->rank);
}

static int collect_sst(const sst_t *t, mlist_t *ml) {
    struct collect_ctx c;
    c.ml = ml;
    /* Lower levels hold newer data: L0 > L1 > L2. Within a level, higher id wins. */
    c.rank = (int64_t)(LSM_NUM_LEVELS - 1 - t->level) * RANK_PER_LEVEL + (int64_t)t->id;
    return sst_iterate(t, collect_sst_cb, &c);
}

/* ---------- flush and compaction ---------- */
static int compact_levels(lsm_store_t *s, int from, int to, int drop_tombstones);

static int flush_memtable(lsm_store_t *s) {
    if (s->mem.n == 0) return 0;
    mt_entry_t **sorted = mt_sorted(&s->mem);
    if (!sorted) return -1;
    sst_item_t *items = calloc(s->mem.n, sizeof(*items));
    if (!items) {
        free(sorted);
        return -1;
    }
    for (size_t i = 0; i < s->mem.n; i++) {
        items[i].key = sorted[i]->key;
        items[i].klen = sorted[i]->klen;
        items[i].val = sorted[i]->val;
        items[i].vlen = sorted[i]->vlen;
        items[i].deleted = sorted[i]->deleted;
    }
    uint64_t id = s->next_file_id++;
    char *path = NULL;
    if (asprintf(&path, "%s/sst-L0-%08llu.sst", s->sst_dir, (unsigned long long)id) < 0) {
        free(items);
        free(sorted);
        return -1;
    }
    sst_t *t = calloc(1, sizeof(*t));
    int rc = t ? sst_write(path, 0, items, s->mem.n, t) : -1;
    free(path);
    free(items);
    free(sorted);
    if (rc != 0) {
        free(t);
        return -1;
    }
    t->id = id;
    if (store_insert_sst(s, t) != 0) {
        unlink(t->path);
        sst_free(t);
        free(t);
        return -1;
    }
    mt_clear(&s->mem);
    if (wal_reset(&s->wal) != 0) return -1;
    s->stats.flushes++;
    return 0;
}

static int maybe_compact(lsm_store_t *s) {
    for (int guard = 0; guard < 32; guard++) {
        if (count_level(s, 0) > LSM_L0_TRIGGER) {
            if (compact_levels(s, 0, 1, 0) != 0) return -1;
            continue;
        }
        if (entries_level(s, 1) > (uint64_t)s->mem_limit * 8u) {
            if (compact_levels(s, 1, 2, 1) != 0) return -1;
            continue;
        }
        break;
    }
    return 0;
}

static int compact_levels(lsm_store_t *s, int from, int to, int drop_tombstones) {
    mlist_t ml;
    memset(&ml, 0, sizeof(ml));
    int have_inputs = 0;
    for (size_t i = 0; i < s->nsst; i++) {
        const sst_t *t = s->ssts[i];
        if (t->level < from || t->level > to) continue;
        have_inputs = 1;
        if (collect_sst(t, &ml) != 0) {
            ml_free(&ml);
            return -1;
        }
    }
    if (!have_inputs) {
        ml_free(&ml);
        return 0;
    }
    ml_sort_dedup(&ml, drop_tombstones);

    sst_t *newt = NULL;
    if (ml.n > 0) {
        sst_item_t *items = calloc(ml.n, sizeof(*items));
        if (!items) {
            ml_free(&ml);
            return -1;
        }
        for (size_t i = 0; i < ml.n; i++) {
            items[i].key = ml.a[i].key;
            items[i].klen = ml.a[i].klen;
            items[i].val = ml.a[i].val;
            items[i].vlen = ml.a[i].vlen;
            items[i].deleted = ml.a[i].deleted;
        }
        uint64_t id = s->next_file_id++;
        char *path = NULL;
        if (asprintf(&path, "%s/sst-L%d-%08llu.sst", s->sst_dir, to,
                     (unsigned long long)id) < 0) {
            free(items);
            ml_free(&ml);
            return -1;
        }
        newt = calloc(1, sizeof(*newt));
        int rc = newt ? sst_write(path, to, items, ml.n, newt) : -1;
        free(path);
        free(items);
        if (rc != 0) {
            free(newt);
            ml_free(&ml);
            return -1;
        }
        newt->id = id;
    }
    ml_free(&ml);

    /* Remove and unlink the old input files. */
    size_t w = 0;
    for (size_t i = 0; i < s->nsst; i++) {
        sst_t *t = s->ssts[i];
        if (t->level >= from && t->level <= to) {
            unlink(t->path);
            sst_free(t);
            free(t);
        } else {
            s->ssts[w++] = t;
        }
    }
    s->nsst = w;
    if (newt) {
        if (store_insert_sst(s, newt) != 0) {
            unlink(newt->path);
            sst_free(newt);
            free(newt);
            return -1;
        }
    }
    lsm_fsync_dir(s->sst_dir);
    s->stats.compactions++;
    return 0;
}

/* ---------- WAL replay ---------- */
static int replay_cb(void *ctx, uint8_t type, const char *key, uint32_t klen,
                     const unsigned char *val, uint32_t vlen) {
    lsm_store_t *s = ctx;
    return mt_put(&s->mem, key, klen, val, vlen, type == WAL_TYPE_DELETE);
}

static int parse_sst_name(const char *name, int *level, uint64_t *id) {
    int lvl = 0, consumed = 0;
    unsigned long long fid = 0;
    if (sscanf(name, "sst-L%d-%llu.sst%n", &lvl, &fid, &consumed) != 2) return -1;
    if (consumed != (int)strlen(name)) return -1;
    if (lvl < 0 || lvl >= LSM_NUM_LEVELS) return -1;
    *level = lvl;
    *id = (uint64_t)fid;
    return 0;
}

static void load_existing_ssts(lsm_store_t *s) {
    DIR *d = opendir(s->sst_dir);
    if (!d) return;
    struct dirent *de;
    while ((de = readdir(d)) != NULL) {
        int level;
        uint64_t id;
        if (parse_sst_name(de->d_name, &level, &id) != 0) continue;
        char *path = NULL;
        if (asprintf(&path, "%s/%s", s->sst_dir, de->d_name) < 0) continue;
        sst_t *t = calloc(1, sizeof(*t));
        if (!t || sst_load(path, t) != 0) {
            free(t);
            s->corrupt_files++;
            char *bad = NULL;
            if (asprintf(&bad, "%s.corrupt", path) >= 0) {
                rename(path, bad);
                free(bad);
            }
            free(path);
            continue;
        }
        free(path);
        t->id = id;
        t->level = level;
        if (store_insert_sst(s, t) != 0) {
            sst_free(t);
            free(t);
            continue;
        }
        if (id >= s->next_file_id) s->next_file_id = id + 1;
    }
    closedir(d);
}

/* ---------- public API ---------- */
lsm_store_t *lsm_open(const char *dir, size_t memtable_limit) {
    return lsm_open_ex(dir, memtable_limit, 0);
}

lsm_store_t *lsm_open_ex(const char *dir, size_t memtable_limit, unsigned flags) {
    if (!dir || dir[0] == 0) return NULL;
    struct stat st;
    if (stat(dir, &st) == 0 && !S_ISDIR(st.st_mode)) return NULL;
    lsm_store_t *s = calloc(1, sizeof(*s));
    if (!s) return NULL;
    s->dir = strdup(dir);
    if (!s->dir) goto fail;
    if (lsm_ensure_dir(dir) != 0) goto fail;
    if (asprintf(&s->wal_path, "%s/wal.log", dir) < 0) goto fail;
    if (asprintf(&s->sst_dir, "%s/sst", dir) < 0) goto fail;
    if (lsm_ensure_dir(s->sst_dir) != 0) goto fail;
    s->mem_limit = memtable_limit ? memtable_limit : 1024;
    s->sync_writes = (flags & LSM_OPEN_NOSYNC) ? 0 : 1;
    s->next_file_id = 1;
    mt_init(&s->mem);
    if (wal_open(&s->wal, s->wal_path, s->sync_writes) != 0) goto fail;
    load_existing_ssts(s);
    int truncated = 0;
    uint64_t good_end = 0;
    if (wal_replay(&s->wal, replay_cb, s, &good_end, &truncated) != 0) goto fail;
    (void)truncated;
    if (s->mem.n >= s->mem_limit) {
        if (flush_memtable(s) != 0) goto fail;
        if (maybe_compact(s) != 0) goto fail;
    }
    return s;
fail:
    lsm_close(s);
    return NULL;
}

void lsm_close(lsm_store_t *s) {
    if (!s) return;
    if (s->mem.n > 0) flush_memtable(s);
    for (size_t i = 0; i < s->nsst; i++) {
        sst_free(s->ssts[i]);
        free(s->ssts[i]);
    }
    free(s->ssts);
    mt_free(&s->mem);
    wal_close(&s->wal);
    free(s->wal_path);
    free(s->sst_dir);
    free(s->dir);
    free(s);
}

static int valid_key(const char *key, size_t klen) {
    return key != NULL && klen > 0 && klen <= LSM_MAX_KEY;
}

int lsm_put(lsm_store_t *s, const char *key, const void *value, size_t vlen) {
    if (!s || !key || vlen > LSM_MAX_VAL || (vlen > 0 && !value)) return -1;
    size_t klen = strlen(key);
    if (!valid_key(key, klen)) return -1;
    if (wal_append(&s->wal, WAL_TYPE_PUT, key, (uint32_t)klen, value, (uint32_t)vlen) != 0)
        return -1;
    if (mt_put(&s->mem, key, (uint32_t)klen, value, (uint32_t)vlen, 0) != 0) return -1;
    s->stats.puts++;
    if (s->mem.n >= s->mem_limit) {
        if (flush_memtable(s) != 0) return -1;
        if (maybe_compact(s) != 0) return -1;
    }
    return 0;
}

int lsm_delete(lsm_store_t *s, const char *key) {
    if (!s || !key) return -1;
    size_t klen = strlen(key);
    if (!valid_key(key, klen)) return -1;
    if (wal_append(&s->wal, WAL_TYPE_DELETE, key, (uint32_t)klen, NULL, 0) != 0) return -1;
    if (mt_put(&s->mem, key, (uint32_t)klen, NULL, 0, 1) != 0) return -1;
    s->stats.deletes++;
    if (s->mem.n >= s->mem_limit) {
        if (flush_memtable(s) != 0) return -1;
        if (maybe_compact(s) != 0) return -1;
    }
    return 0;
}

int lsm_get(lsm_store_t *s, const char *key, void **value, size_t *vlen) {
    if (value) *value = NULL;
    if (vlen) *vlen = 0;
    if (!s || !key || !value || !vlen) return -1;
    size_t klen = strlen(key);
    if (!valid_key(key, klen)) return -1;
    s->stats.gets++;
    unsigned char *mv = NULL;
    uint32_t mvl = 0;
    int mdel = 0;
    int r = mt_get(&s->mem, key, (uint32_t)klen, &mv, &mvl, &mdel);
    if (r < 0) return -1;
    if (r == 1) {
        if (mdel) {
            s->stats.misses++;
            return 0;
        }
        *value = mv;
        *vlen = mvl;
        s->stats.hits++;
        return 1;
    }
    for (int lvl = 0; lvl < LSM_NUM_LEVELS; lvl++) {
        for (size_t i = s->nsst; i > 0; i--) {
            const sst_t *t = s->ssts[i - 1];
            if (t->level != lvl) continue;
            if (!bloom_maybe(&t->bloom, key, (uint32_t)klen)) {
                s->stats.bloom_filtered++;
                continue;
            }
            s->stats.sst_lookups++;
            unsigned char *v = NULL;
            uint32_t vl = 0;
            int del = 0;
            int sr = sst_get(t, key, (uint32_t)klen, &v, &vl, &del);
            if (sr < 0) return -1;
            if (sr == 1) {
                if (del) {
                    s->stats.misses++;
                    return 0;
                }
                *value = v;
                *vlen = vl;
                s->stats.hits++;
                return 1;
            }
        }
    }
    s->stats.misses++;
    return 0;
}

int lsm_compact(lsm_store_t *s) {
    if (!s) return -1;
    if (flush_memtable(s) != 0) return -1;
    if (s->nsst == 0) return 0;
    if (compact_levels(s, 0, LSM_NUM_LEVELS - 1, 1) != 0) return -1;
    return maybe_compact(s);
}

int lsm_scan(lsm_store_t *s, const char *prefix, lsm_scan_cb cb, void *ctx) {
    if (!s || !cb) return -1;
    if (!prefix) prefix = "";
    size_t plen = strlen(prefix);
    mlist_t ml;
    memset(&ml, 0, sizeof(ml));
    for (size_t i = 0; i < s->mem.n; i++) {
        mt_entry_t *e = &s->mem.entries[i];
        if (ml_push(&ml, e->key, e->klen, e->val, e->vlen, e->deleted, INT64_MAX) != 0) {
            ml_free(&ml);
            return -1;
        }
    }
    for (size_t i = 0; i < s->nsst; i++) {
        if (collect_sst(s->ssts[i], &ml) != 0) {
            ml_free(&ml);
            return -1;
        }
    }
    ml_sort_dedup(&ml, 1);
    int rc = 0;
    for (size_t i = 0; i < ml.n; i++) {
        mitem_t *m = &ml.a[i];
        if (m->klen < plen || (plen && memcmp(m->key, prefix, plen) != 0)) continue;
        char *kz = malloc(m->klen + 1);
        if (!kz) {
            rc = -1;
            break;
        }
        memcpy(kz, m->key, m->klen);
        kz[m->klen] = 0;
        int cr = cb(ctx, kz, m->val, m->vlen);
        free(kz);
        if (cr != 0) break;
    }
    ml_free(&ml);
    return rc;
}

int lsm_verify(lsm_store_t *s) {
    if (!s) return -1;
    int bad = s->corrupt_files;
    for (size_t i = 0; i < s->nsst; i++) {
        if (sst_verify(s->ssts[i]->path) != 0) bad++;
    }
    return bad == 0 ? 0 : -1;
}

int lsm_corrupt_files(lsm_store_t *s) {
    return s ? s->corrupt_files : 0;
}

int lsm_stats(lsm_store_t *s, lsm_stats_t *out) {
    if (!s || !out) return -1;
    *out = s->stats;
    out->mem_entries = s->mem.n;
    for (int l = 0; l < LSM_NUM_LEVELS; l++) out->sst_files[l] = count_level(s, l);
    struct stat st;
    if (fstat(s->wal.fd, &st) == 0) out->wal_bytes = (uint64_t)st.st_size;
    return 0;
}

void lsm_free_value(void *value) {
    free(value);
}

int lsm_benchmark(lsm_store_t *s, uint64_t n, lsm_bench_result_t *out) {
    if (!s || !out) return -1;
    struct timeval t0, t1;
    char key[64], val[128];
    gettimeofday(&t0, NULL);
    for (uint64_t i = 0; i < n; i++) {
        int kl = snprintf(key, sizeof key, "bench-%012llu", (unsigned long long)i);
        int vl = snprintf(val, sizeof val, "value-%012llu-abcdefghijklmnopqrstuvwxyz",
                          (unsigned long long)i);
        if (lsm_put(s, key, val, (size_t)vl) != 0) return -1;
        (void)kl;
    }
    gettimeofday(&t1, NULL);
    out->inserts = n;
    out->seconds = (double)(t1.tv_sec - t0.tv_sec) +
                   (double)(t1.tv_usec - t0.tv_usec) / 1e6;
    return 0;
}
