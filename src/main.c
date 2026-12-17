#define _GNU_SOURCE
#include "lsmtree.h"

#include <dirent.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/time.h>
#include <time.h>

static void usage(void) {
    fprintf(stderr,
            "usage: lsmtree <dir> put <key> <value>\n"
            "       lsmtree <dir> get <key>\n"
            "       lsmtree <dir> delete <key>\n"
            "       lsmtree <dir> scan [prefix]\n"
            "       lsmtree <dir> compact\n"
            "       lsmtree <dir> stats\n"
            "       lsmtree <dir> verify\n"
            "       lsmtree <dir> bench <n> [--nosync]\n");
}

static int print_item(void *ctx, const char *key, const void *value, size_t vlen) {
    (void)ctx;
    fwrite(key, 1, strlen(key), stdout);
    fputc('\t', stdout);
    if (vlen) fwrite(value, 1, vlen, stdout);
    fputc('\n', stdout);
    return 0;
}

static uint64_t dir_size(const char *path) {
    DIR *d = opendir(path);
    if (!d) return 0;
    uint64_t total = 0;
    struct dirent *de;
    while ((de = readdir(d)) != NULL) {
        if (de->d_name[0] == '.') continue;
        char *p = NULL;
        if (asprintf(&p, "%s/%s", path, de->d_name) < 0) continue;
        struct stat st;
        if (lstat(p, &st) == 0 && S_ISREG(st.st_mode)) total += (uint64_t)st.st_size;
        free(p);
    }
    closedir(d);
    return total;
}

static double now_sec(void) {
    struct timeval tv;
    gettimeofday(&tv, NULL);
    return (double)tv.tv_sec + (double)tv.tv_usec / 1e6;
}

static int cmd_bench(const char *dir, uint64_t n, int nosync) {
    char *bdir = NULL;
    if (asprintf(&bdir, "%s/bench-tmp", dir) < 0) return 1;
    char cmd[4096];
    snprintf(cmd, sizeof cmd, "rm -rf '%s'", bdir);
    if (system(cmd) != 0) { /* best effort */ }
    lsm_store_t *s = lsm_open_ex(bdir, 1024, nosync ? LSM_OPEN_NOSYNC : 0);
    if (!s) {
        fprintf(stderr, "bench: open failed\n");
        free(bdir);
        return 1;
    }
    double t0 = now_sec();
    for (uint64_t i = 0; i < n; i++) {
        char key[64], val[160];
        snprintf(key, sizeof key, "key-%012llu", (unsigned long long)i);
        int vl = snprintf(val, sizeof val,
                          "value-%012llu-payload-0123456789abcdefghijklmnopqrstuvwxyz",
                          (unsigned long long)i);
        if (lsm_put(s, key, val, (size_t)vl) != 0) {
            fprintf(stderr, "bench: put failed at %llu\n", (unsigned long long)i);
            lsm_close(s);
            free(bdir);
            return 1;
        }
    }
    double t_put = now_sec() - t0;

    /* Random reads with a xorshift permutation. */
    uint64_t seed = 0x9e3779b97f4a7c15ull;
    t0 = now_sec();
    uint64_t found = 0;
    for (uint64_t i = 0; i < n; i++) {
        seed ^= seed << 13;
        seed ^= seed >> 7;
        seed ^= seed << 17;
        uint64_t idx = seed % n;
        char key[64];
        snprintf(key, sizeof key, "key-%012llu", (unsigned long long)idx);
        void *v = NULL;
        size_t vl = 0;
        int r = lsm_get(s, key, &v, &vl);
        if (r == 1) {
            found++;
            lsm_free_value(v);
        }
    }
    double t_get = now_sec() - t0;

    t0 = now_sec();
    for (uint64_t i = 0; i < n; i++) {
        char key[64];
        snprintf(key, sizeof key, "absent-%012llu", (unsigned long long)i);
        void *v = NULL;
        size_t vl = 0;
        int r = lsm_get(s, key, &v, &vl);
        if (r == 1) lsm_free_value(v);
    }
    double t_miss = now_sec() - t0;

    lsm_stats_t st;
    lsm_stats(s, &st);
    uint64_t bytes = dir_size(bdir);
    printf("puts=%llu put_seconds=%.4f put_ops_per_sec=%.0f\n",
           (unsigned long long)n, t_put, t_put > 0 ? (double)n / t_put : 0.0);
    printf("gets=%llu found=%llu get_seconds=%.4f get_ops_per_sec=%.0f\n",
           (unsigned long long)n, (unsigned long long)found, t_get,
           t_get > 0 ? (double)n / t_get : 0.0);
    printf("misses=%llu miss_seconds=%.4f miss_ops_per_sec=%.0f\n",
           (unsigned long long)n, t_miss, t_miss > 0 ? (double)n / t_miss : 0.0);
    printf("flushes=%llu compactions=%llu sst_lookups=%llu bloom_filtered=%llu\n",
           (unsigned long long)st.flushes, (unsigned long long)st.compactions,
           (unsigned long long)st.sst_lookups, (unsigned long long)st.bloom_filtered);
    printf("sst_files=%llu/%llu/%llu disk_bytes=%llu\n",
           (unsigned long long)st.sst_files[0], (unsigned long long)st.sst_files[1],
           (unsigned long long)st.sst_files[2], (unsigned long long)bytes);
    lsm_close(s);
    snprintf(cmd, sizeof cmd, "rm -rf '%s'", bdir);
    if (system(cmd) != 0) { /* best effort */ }
    free(bdir);
    return 0;
}

int main(int argc, char **argv) {
    if (argc < 3) {
        usage();
        return 2;
    }
    const char *dir = argv[1];
    const char *cmd = argv[2];
    if (strcmp(cmd, "bench") == 0) {
        if (argc < 4) {
            usage();
            return 2;
        }
        int nosync = 0;
        for (int i = 4; i < argc; i++)
            if (strcmp(argv[i], "--nosync") == 0) nosync = 1;
        char *end = NULL;
        unsigned long long n = strtoull(argv[3], &end, 10);
        if (!end || *end != 0 || n == 0) {
            fprintf(stderr, "invalid count\n");
            return 2;
        }
        return cmd_bench(dir, n, nosync);
    }
    lsm_store_t *s = lsm_open(dir, 1024);
    if (!s) {
        fprintf(stderr, "open failed\n");
        return 1;
    }
    int rc = 0;
    if (strcmp(cmd, "put") == 0 && argc == 5) {
        if (lsm_put(s, argv[3], argv[4], strlen(argv[4])) != 0) {
            fprintf(stderr, "put failed\n");
            rc = 1;
        }
    } else if (strcmp(cmd, "get") == 0 && argc == 4) {
        void *v = NULL;
        size_t vl = 0;
        int r = lsm_get(s, argv[3], &v, &vl);
        if (r == 1) {
            if (vl) fwrite(v, 1, vl, stdout);
            fputc('\n', stdout);
            lsm_free_value(v);
        } else if (r == 0) {
            fprintf(stderr, "not found\n");
            rc = 1;
        } else {
            fprintf(stderr, "get failed\n");
            rc = 1;
        }
    } else if (strcmp(cmd, "delete") == 0 && argc == 4) {
        if (lsm_delete(s, argv[3]) != 0) {
            fprintf(stderr, "delete failed\n");
            rc = 1;
        }
    } else if (strcmp(cmd, "scan") == 0 && (argc == 3 || argc == 4)) {
        if (lsm_scan(s, argc == 4 ? argv[3] : "", print_item, NULL) != 0) {
            fprintf(stderr, "scan failed\n");
            rc = 1;
        }
    } else if (strcmp(cmd, "compact") == 0 && argc == 3) {
        if (lsm_compact(s) != 0) {
            fprintf(stderr, "compact failed\n");
            rc = 1;
        }
    } else if (strcmp(cmd, "stats") == 0 && argc == 3) {
        lsm_stats_t st;
        if (lsm_stats(s, &st) != 0) {
            rc = 1;
        } else {
            printf("puts=%llu deletes=%llu gets=%llu hits=%llu misses=%llu\n",
                   (unsigned long long)st.puts, (unsigned long long)st.deletes,
                   (unsigned long long)st.gets, (unsigned long long)st.hits,
                   (unsigned long long)st.misses);
            printf("flushes=%llu compactions=%llu sst_lookups=%llu bloom_filtered=%llu\n",
                   (unsigned long long)st.flushes, (unsigned long long)st.compactions,
                   (unsigned long long)st.sst_lookups, (unsigned long long)st.bloom_filtered);
            printf("sst_files=%llu/%llu/%llu mem_entries=%llu wal_bytes=%llu\n",
                   (unsigned long long)st.sst_files[0], (unsigned long long)st.sst_files[1],
                   (unsigned long long)st.sst_files[2], (unsigned long long)st.mem_entries,
                   (unsigned long long)st.wal_bytes);
        }
    } else if (strcmp(cmd, "verify") == 0 && argc == 3) {
        int bad = lsm_corrupt_files(s);
        if (lsm_verify(s) != 0) {
            printf("verify failed: corrupt_files=%d\n", bad);
            rc = 1;
        } else {
            printf("verify ok: corrupt_files=0\n");
        }
    } else {
        usage();
        rc = 2;
    }
    lsm_close(s);
    return rc;
}
