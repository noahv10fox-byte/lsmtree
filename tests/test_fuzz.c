#define _GNU_SOURCE
/* Mutation fuzzer for the SSTable and WAL parsers.
 * It builds a valid store, then feeds mutated copies into lsm_open.
 * Run this binary under ASan/UBSan (make ASAN=1 fuzz). */
#include "lsmtree.h"

#include <dirent.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

static uint64_t rng_state = 0x243f6a8885a308d3ull;
static uint64_t rnd(void) {
    rng_state ^= rng_state << 13;
    rng_state ^= rng_state >> 7;
    rng_state ^= rng_state << 17;
    return rng_state;
}

static void rmrf(const char *p) {
    char cmd[1024];
    snprintf(cmd, sizeof cmd, "rm -rf '%s'", p);
    if (system(cmd) != 0) { /* ignore */ }
}

static unsigned char *read_file(const char *path, size_t *len) {
    *len = 0;
    FILE *f = fopen(path, "rb");
    if (!f) return NULL;
    fseek(f, 0, SEEK_END);
    long sz = ftell(f);
    fseek(f, 0, SEEK_SET);
    if (sz < 0) {
        fclose(f);
        return NULL;
    }
    unsigned char *buf = malloc((size_t)sz ? (size_t)sz : 1);
    if (!buf) {
        fclose(f);
        return NULL;
    }
    size_t n = fread(buf, 1, (size_t)sz, f);
    fclose(f);
    *len = n;
    return buf;
}

static void write_file(const char *path, const unsigned char *buf, size_t len) {
    FILE *f = fopen(path, "wb");
    if (!f) return;
    if (len) fwrite(buf, 1, len, f);
    fclose(f);
}

static void mutate(unsigned char *buf, size_t *len, size_t cap) {
    size_t n = *len;
    int rounds = 1 + (int)(rnd() % 6);
    for (int r = 0; r < rounds; r++) {
        switch (rnd() % 6) {
        case 0:
            if (n) buf[rnd() % n] ^= (unsigned char)(1u << (rnd() % 8));
            break;
        case 1:
            if (n) buf[rnd() % n] = (unsigned char)rnd();
            break;
        case 2:
            n = n ? rnd() % n : 0;
            break;
        case 3:
            if (n < cap) buf[n++] = (unsigned char)rnd();
            break;
        case 4:
            if (n >= 4) {
                size_t pos = rnd() % (n - 3);
                unsigned char v = (unsigned char)rnd();
                memset(buf + pos, v, 4);
            }
            break;
        default:
            if (n) {
                size_t pos = rnd() % n;
                buf[pos] = (unsigned char)(0x80u >> (rnd() % 8));
            }
            break;
        }
    }
    *len = n;
}

int main(void) {
    const char *iters_env = getenv("FUZZ_ITERS");
    int iters = iters_env ? atoi(iters_env) : 150;
    if (iters < 1) iters = 1;

    char root[256];
    snprintf(root, sizeof root, "/tmp/lsmtree-fuzz-%ld", (long)getpid());
    rmrf(root);
    if (mkdir(root, 0755) != 0) return 1;

    /* Seed store: create SSTs and a WAL with live data. */
    char seed[512];
    snprintf(seed, sizeof seed, "%s/seed", root);
    lsm_store_t *s = lsm_open(seed, 4);
    if (!s) return 1;
    char k[32], v[32];
    for (int i = 0; i < 40; i++) {
        snprintf(k, sizeof k, "fuzzkey%03d", i);
        snprintf(v, sizeof v, "fuzzval%03d", i);
        if (lsm_put(s, k, v, strlen(v)) != 0) return 1;
    }
    /* Copy the directory while the WAL is live to get a WAL seed. */
    char seedcopy[512];
    snprintf(seedcopy, sizeof seedcopy, "%s/seedcopy", root);
    char cmd[1200];
    snprintf(cmd, sizeof cmd, "cp -r '%s' '%s'", seed, seedcopy);
    if (system(cmd) != 0) return 1;
    lsm_close(s);

    char walpath[700];
    snprintf(walpath, sizeof walpath, "%s/wal.log", seedcopy);
    size_t wal_len = 0;
    unsigned char *wal = read_file(walpath, &wal_len);

    char sstpath[700];
    snprintf(sstpath, sizeof sstpath, "%s/sst", seed);
    char sstfile[1024];
    snprintf(sstfile, sizeof sstfile, "%s/sst-L0-00000001.sst", sstpath);
    size_t sst_len = 0;
    unsigned char *sst = read_file(sstfile, &sst_len);
    if (!sst) {
        /* Fall back to the first SST found. */
        DIR *d = opendir(sstpath);
        if (d) {
            struct dirent *de;
            while ((de = readdir(d)) != NULL) {
                if (strncmp(de->d_name, "sst-", 4) == 0) {
                    snprintf(sstfile, sizeof sstfile, "%s/%s", sstpath, de->d_name);
                    sst = read_file(sstfile, &sst_len);
                    break;
                }
            }
            closedir(d);
        }
    }
    if (!sst) return 1;

    size_t cap = (sst_len > wal_len ? sst_len : wal_len) + 64;
    unsigned char *scratch = malloc(cap);
    if (!scratch) return 1;
    int opens_ok = 0, corrupt_seen = 0;

    for (int it = 0; it < iters; it++) {
        char dir[512];
        snprintf(dir, sizeof dir, "%s/case", root);
        rmrf(dir);
        char sstdir[600];
        snprintf(sstdir, sizeof sstdir, "%s/sst", dir);
        snprintf(cmd, sizeof cmd, "mkdir -p '%s'", sstdir);
        if (system(cmd) != 0) return 1;

        /* Mutated SST file. */
        size_t n = sst_len;
        if (n > cap) n = cap;
        memcpy(scratch, sst, n);
        if (rnd() % 4 == 0) {
            /* Fully random garbage instead of the seed. */
            n = 8 + (size_t)(rnd() % 200);
            for (size_t i = 0; i < n; i++) scratch[i] = (unsigned char)rnd();
        } else {
            mutate(scratch, &n, cap);
        }
        char out[1200];
        snprintf(out, sizeof out, "%s/sst-L0-%08llu.sst", sstdir,
                 (unsigned long long)(1 + rnd() % 20));
        write_file(out, scratch, n);

        /* Mutated WAL file. */
        if (wal && rnd() % 2 == 0) {
            size_t wn = wal_len;
            if (wn > cap) wn = cap;
            memcpy(scratch, wal, wn);
            mutate(scratch, &wn, cap);
            char wpath[700];
            snprintf(wpath, sizeof wpath, "%s/wal.log", dir);
            write_file(wpath, scratch, wn);
        }

        lsm_store_t *h = lsm_open_ex(dir, 4, LSM_OPEN_NOSYNC);
        if (!h) continue;
        opens_ok++;
        if (lsm_corrupt_files(h) > 0) corrupt_seen++;
        for (int i = 0; i < 40; i += 3) {
            snprintf(k, sizeof k, "fuzzkey%03d", i);
            void *val = NULL;
            size_t vl = 0;
            if (lsm_get(h, k, &val, &vl) == 1) lsm_free_value(val);
        }
        lsm_scan(h, "fuzz", NULL, NULL);
        lsm_close(h);
    }

    free(scratch);
    free(wal);
    free(sst);
    rmrf(root);
    printf("lsmtree fuzz passed: %d iterations, %d opens, %d corrupt files quarantined\n",
           iters, opens_ok, corrupt_seen);
    (void)corrupt_seen;
    return 0;
}
