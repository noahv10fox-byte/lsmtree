#include "lsm_internal.h"

#include <stdlib.h>
#include <string.h>

size_t bloom_size_for(uint64_t nkeys) {
    /* 10 bits per key (about 1% false positives with 7 probes). */
    uint64_t bits = nkeys * 10ull;
    if (bits < 64) bits = 64;
    bits = (bits + 7ull) & ~7ull;
    return (size_t)(bits / 8ull);
}

void bloom_build(bloom_t *b, uint64_t nkeys) {
    b->nbytes = bloom_size_for(nkeys);
    b->nbits = b->nbytes * 8;
    b->probes = LSM_BLOOM_PROBES;
    b->bits = calloc(b->nbytes, 1);
}

void bloom_free(bloom_t *b) {
    free(b->bits);
    b->bits = NULL;
    b->nbytes = 0;
    b->nbits = 0;
}

static void bloom_probe(const bloom_t *b, const char *key, uint32_t klen, size_t *out,
                        uint32_t probes) {
    uint64_t h1 = lsm_fnv1a(key, klen);
    uint64_t h2 = lsm_mix64(h1 ^ 0x9e3779b97f4a7c15ull);
    if (h2 == 0) h2 = 0x9e3779b97f4a7c15ull;
    for (uint32_t i = 0; i < probes; i++) {
        size_t bit = (size_t)((h1 + (uint64_t)i * h2) % (uint64_t)b->nbits);
        out[i] = bit;
    }
}

void bloom_add(bloom_t *b, const char *key, uint32_t klen) {
    if (!b->bits || b->nbits == 0) return;
    size_t bits[LSM_BLOOM_PROBES];
    bloom_probe(b, key, klen, bits, b->probes);
    for (uint32_t i = 0; i < b->probes; i++)
        b->bits[bits[i] >> 3] |= (unsigned char)(1u << (bits[i] & 7u));
}

int bloom_maybe(const bloom_t *b, const char *key, uint32_t klen) {
    if (!b->bits || b->nbits == 0) return 1;
    size_t bits[LSM_BLOOM_PROBES];
    bloom_probe(b, key, klen, bits, b->probes);
    for (uint32_t i = 0; i < b->probes; i++) {
        if (!(b->bits[bits[i] >> 3] & (1u << (bits[i] & 7u)))) return 0;
    }
    return 1;
}
