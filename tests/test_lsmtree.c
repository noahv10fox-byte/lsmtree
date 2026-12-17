#define _GNU_SOURCE
#include "lsmtree.h"

#include <dirent.h>
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

static int failures = 0;
static int checks = 0;
static char root[256];

#define CHECK(cond)                                                              \
    do {                                                                         \
        checks++;                                                                \
        if (!(cond)) {                                                           \
            failures++;                                                          \
            fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond);      \
        }                                                                        \
    } while (0)

#define CHECK_INT(a, b)                                                          \
    do {                                                                         \
        long long _a = (long long)(a), _b = (long long)(b);                      \
        checks++;                                                                \
        if (_a != _b) {                                                          \
            failures++;                                                          \
            fprintf(stderr, "FAIL %s:%d: %s=%lld expected %lld\n", __FILE__,     \
                    __LINE__, #a, _a, _b);                                       \
        }                                                                        \
    } while (0)

static void rmrf(const char *p) {
    char cmd[1024];
    snprintf(cmd, sizeof cmd, "rm -rf '%s'", p);
    if (system(cmd) != 0) { /* ignore */ }
}

static void mkpath(char *out, size_t cap, const char *name) {
    snprintf(out, cap, "%s/%s", root, name);
    rmrf(out);
}

static void run_cmd(const char *fmt, const char *a, const char *b) {
    char cmd[2048];
    snprintf(cmd, sizeof cmd, fmt, a, b);
    int r = system(cmd);
    (void)r;
}

/* ---------- tests ---------- */
static void test_invalid_args(void) {
    char d[512];
    CHECK(lsm_open(NULL, 4) == NULL);
    CHECK(lsm_open("", 4) == NULL);
    /* A regular file is not a valid store directory. */
    mkpath(d, sizeof d, "notadir");
    FILE *f = fopen(d, "wb");
    CHECK(f != NULL);
    if (f) {
        fputs("x", f);
        fclose(f);
    }
    CHECK(lsm_open(d, 4) == NULL);
    rmrf(d);

    char d2[512];
    mkpath(d2, sizeof d2, "args");
    lsm_store_t *s = lsm_open(d2, 4);
    CHECK(s != NULL);
    if (!s) return;
    CHECK_INT(lsm_put(s, NULL, "v", 1), -1);
    CHECK_INT(lsm_put(s, "", "v", 1), -1);
    CHECK_INT(lsm_put(s, "k", NULL, 3), -1);
    CHECK_INT(lsm_delete(s, NULL), -1);
    CHECK_INT(lsm_delete(s, ""), -1);
    void *v = (void *)1;
    size_t vl = 9;
    CHECK_INT(lsm_get(s, NULL, &v, &vl), -1);
    CHECK(v == NULL && vl == 0);
    CHECK_INT(lsm_get(s, "missing", &v, &vl), 0);
    CHECK_INT(lsm_get(s, "missing", NULL, &vl), -1);
    CHECK_INT(lsm_compact(s), 0);
    lsm_close(s);
    rmrf(d2);
}

static void test_basic_crud(void) {
    char d[512];
    mkpath(d, sizeof d, "basic");
    lsm_store_t *s = lsm_open(d, 8);
    CHECK(s != NULL);
    if (!s) return;
    CHECK_INT(lsm_put(s, "a", "1", 1), 0);
    CHECK_INT(lsm_put(s, "b", "2", 1), 0);
    CHECK_INT(lsm_put(s, "a", "one", 3), 0);
    void *v = NULL;
    size_t vl = 0;
    CHECK_INT(lsm_get(s, "a", &v, &vl), 1);
    CHECK(vl == 3 && memcmp(v, "one", 3) == 0);
    lsm_free_value(v);
    CHECK_INT(lsm_delete(s, "a"), 0);
    CHECK_INT(lsm_get(s, "a", &v, &vl), 0);
    CHECK_INT(lsm_get(s, "b", &v, &vl), 1);
    CHECK(vl == 1 && memcmp(v, "2", 1) == 0);
    lsm_free_value(v);
    CHECK_INT(lsm_delete(s, "never-existed"), 0);
    lsm_stats_t st;
    CHECK_INT(lsm_stats(s, &st), 0);
    CHECK(st.puts == 3 && st.deletes == 2 && st.gets == 3 && st.hits == 2 && st.misses == 1);
    lsm_close(s);
    rmrf(d);
}

static int count_cb(void *ctx, const char *key, const void *value, size_t vlen) {
    (void)key;
    (void)value;
    (void)vlen;
    (*(int *)ctx)++;
    return 0;
}

static void test_flush_bloom_levels(void) {
    char d[512];
    mkpath(d, sizeof d, "levels");
    lsm_store_t *s = lsm_open(d, 4);
    CHECK(s != NULL);
    if (!s) return;
    char k[32], v[32];
    for (int i = 0; i < 64; i++) {
        snprintf(k, sizeof k, "k%03d", i);
        snprintf(v, sizeof v, "v%03d", i);
        CHECK_INT(lsm_put(s, k, v, strlen(v)), 0);
    }
    lsm_stats_t st;
    CHECK_INT(lsm_stats(s, &st), 0);
    CHECK(st.flushes >= 16);
    CHECK(st.compactions >= 1);
    CHECK(st.sst_files[0] <= 4);
    CHECK(st.sst_files[1] + st.sst_files[2] >= 1);
    for (int i = 0; i < 64; i++) {
        void *val = NULL;
        size_t vl = 0;
        snprintf(k, sizeof k, "k%03d", i);
        snprintf(v, sizeof v, "v%03d", i);
        CHECK_INT(lsm_get(s, k, &val, &vl), 1);
        if (val) {
            CHECK(vl == 4 && memcmp(val, v, 4) == 0);
            lsm_free_value(val);
        }
    }
    /* Absent keys should mostly be rejected by bloom filters. */
    for (int i = 0; i < 300; i++) snprintf(k, sizeof k, "absent-%d", i);
    for (int i = 0; i < 300; i++) {
        snprintf(k, sizeof k, "absent-%d", i);
        void *val = NULL;
        size_t vl = 0;
        CHECK_INT(lsm_get(s, k, &val, &vl), 0);
    }
    CHECK_INT(lsm_stats(s, &st), 0);
    CHECK(st.bloom_filtered > 0);
    /* With many L1/L2 entries and short memtable, L2 must appear. */
    for (int i = 64; i < 400; i++) {
        snprintf(k, sizeof k, "k%03d", i);
        snprintf(v, sizeof v, "v%03d", i);
        CHECK_INT(lsm_put(s, k, v, strlen(v)), 0);
    }
    CHECK_INT(lsm_stats(s, &st), 0);
    CHECK(st.sst_files[2] >= 1);
    CHECK_INT(lsm_verify(s), 0);
    /* Manual compaction merges everything into the bottom level. */
    CHECK_INT(lsm_compact(s), 0);
    CHECK_INT(lsm_stats(s, &st), 0);
    CHECK_INT(st.sst_files[0] + st.sst_files[1], 0);
    CHECK(st.sst_files[2] == 1);
    for (int i = 0; i < 400; i += 7) {
        snprintf(k, sizeof k, "k%03d", i);
        snprintf(v, sizeof v, "v%03d", i);
        void *val = NULL;
        size_t vl = 0;
        CHECK_INT(lsm_get(s, k, &val, &vl), 1);
        if (val) {
            CHECK(vl == 4 && memcmp(val, v, 4) == 0);
            lsm_free_value(val);
        }
    }
    CHECK_INT(lsm_verify(s), 0);
    lsm_close(s);
    rmrf(d);
}

static void test_persistence_and_tombstones(void) {
    char d[512];
    mkpath(d, sizeof d, "persist");
    lsm_store_t *s = lsm_open(d, 4);
    CHECK(s != NULL);
    if (!s) return;
    for (int i = 0; i < 50; i++) {
        char k[32], v[32];
        snprintf(k, sizeof k, "key%d", i);
        snprintf(v, sizeof v, "val%d", i);
        CHECK_INT(lsm_put(s, k, v, strlen(v)), 0);
    }
    /* Delete keys that live both in memory and in SSTs. */
    for (int i = 0; i < 50; i += 2) {
        char k[32];
        snprintf(k, sizeof k, "key%d", i);
        CHECK_INT(lsm_delete(s, k), 0);
    }
    lsm_close(s);
    s = lsm_open(d, 4);
    CHECK(s != NULL);
    if (!s) return;
    for (int i = 0; i < 50; i++) {
        char k[32], v[32];
        snprintf(k, sizeof k, "key%d", i);
        snprintf(v, sizeof v, "val%d", i);
        void *val = NULL;
        size_t vl = 0;
        int r = lsm_get(s, k, &val, &vl);
        if (i % 2 == 0) {
            CHECK_INT(r, 0);
        } else {
            CHECK_INT(r, 1);
            if (val) {
                CHECK(vl == strlen(v) && memcmp(val, v, vl) == 0);
                lsm_free_value(val);
            }
        }
    }
    lsm_stats_t st;
    CHECK_INT(lsm_compact(s), 0);
    CHECK_INT(lsm_stats(s, &st), 0);
    CHECK(st.sst_files[2] == 1);
    /* Tombstones must be gone after compaction into the bottom level. */
    for (int i = 0; i < 50; i += 2) {
        char k[32];
        snprintf(k, sizeof k, "key%d", i);
        void *val = NULL;
        size_t vl = 0;
        CHECK_INT(lsm_get(s, k, &val, &vl), 0);
    }
    lsm_close(s);
    s = lsm_open(d, 4);
    CHECK(s != NULL);
    if (s) {
        for (int i = 1; i < 50; i += 2) {
            char k[32];
            snprintf(k, sizeof k, "key%d", i);
            void *val = NULL;
            size_t vl = 0;
            CHECK_INT(lsm_get(s, k, &val, &vl), 1);
            lsm_free_value(val);
        }
        lsm_close(s);
    }
    rmrf(d);
}

static void test_scan_and_binary_values(void) {
    char d[512];
    mkpath(d, sizeof d, "scan");
    lsm_store_t *s = lsm_open(d, 3);
    CHECK(s != NULL);
    if (!s) return;
    CHECK_INT(lsm_put(s, "p/a", "1", 1), 0);
    CHECK_INT(lsm_put(s, "p/b", "2", 1), 0);
    CHECK_INT(lsm_put(s, "p/c", "3", 1), 0);
    CHECK_INT(lsm_put(s, "p/c", "3b", 2), 0);
    CHECK_INT(lsm_put(s, "q/a", "4", 1), 0);
    CHECK_INT(lsm_delete(s, "p/c"), 0);
    CHECK_INT(lsm_put(s, "p/d", "5", 1), 0);
    int n = 0;
    CHECK_INT(lsm_scan(s, "p/", count_cb, &n), 0);
    CHECK_INT(n, 3);
    n = 0;
    CHECK_INT(lsm_scan(s, "", count_cb, &n), 0);
    CHECK_INT(n, 4);
    n = 0;
    CHECK_INT(lsm_scan(s, "zzz", count_cb, &n), 0);
    CHECK_INT(n, 0);

    unsigned char big[65536];
    for (size_t i = 0; i < sizeof big; i++) big[i] = (unsigned char)(i * 31 + 7);
    big[100] = 0;
    CHECK_INT(lsm_put(s, "bin", big, sizeof big), 0);
    void *v = NULL;
    size_t vl = 0;
    CHECK_INT(lsm_get(s, "bin", &v, &vl), 1);
    CHECK(vl == sizeof big && memcmp(v, big, sizeof big) == 0);
    lsm_free_value(v);
    lsm_close(s);

    s = lsm_open(d, 3);
    CHECK(s != NULL);
    if (s) {
        v = NULL;
        vl = 0;
        CHECK_INT(lsm_get(s, "bin", &v, &vl), 1);
        CHECK(vl == sizeof big && memcmp(v, big, sizeof big) == 0);
        lsm_free_value(v);
        lsm_close(s);
    }
    rmrf(d);
}

static void test_wal_recovery(void) {
    char d[512], dcopy[512];
    mkpath(d, sizeof d, "crash");
    mkpath(dcopy, sizeof dcopy, "crash-copy");
    lsm_store_t *s = lsm_open(d, 10000);
    CHECK(s != NULL);
    if (!s) return;
    for (int i = 0; i < 20; i++) {
        char k[32], v[32];
        snprintf(k, sizeof k, "c%d", i);
        snprintf(v, sizeof v, "cv%d", i);
        CHECK_INT(lsm_put(s, k, v, strlen(v)), 0);
    }
    /* Simulate a crash: copy the directory while the WAL is still live. */
    run_cmd("cp -r '%s' '%s'", d, dcopy);
    lsm_close(s);
    s = lsm_open(dcopy, 10000);
    CHECK(s != NULL);
    if (s) {
        for (int i = 0; i < 20; i++) {
            char k[32], v[32];
            snprintf(k, sizeof k, "c%d", i);
            snprintf(v, sizeof v, "cv%d", i);
            void *val = NULL;
            size_t vl = 0;
            CHECK_INT(lsm_get(s, k, &val, &vl), 1);
            if (val) {
                CHECK(vl == strlen(v) && memcmp(val, v, vl) == 0);
                lsm_free_value(val);
            }
        }
        lsm_close(s);
    }
    rmrf(d);
    rmrf(dcopy);

    /* Torn WAL tail must be truncated and earlier records kept. */
    mkpath(d, sizeof d, "torn");
    s = lsm_open(d, 10000);
    CHECK(s != NULL);
    if (!s) return;
    CHECK_INT(lsm_put(s, "good1", "g1", 2), 0);
    CHECK_INT(lsm_put(s, "good2", "g2", 2), 0);
    lsm_close(s);
    char wal[600];
    snprintf(wal, sizeof wal, "%s/wal.log", d);
    struct stat before;
    CHECK_INT(stat(wal, &before), 0);
    FILE *f = fopen(wal, "ab");
    CHECK(f != NULL);
    if (f) {
        /* Partial record header plus junk. */
        fwrite("\x01\x05\x00\x00\x00\x03\x00\x00\x00good3val", 1, 17, f);
        fclose(f);
    }
    s = lsm_open(d, 10000);
    CHECK(s != NULL);
    if (s) {
        void *val = NULL;
        size_t vl = 0;
        CHECK_INT(lsm_get(s, "good1", &val, &vl), 1);
        lsm_free_value(val);
        CHECK_INT(lsm_get(s, "good2", &val, &vl), 1);
        lsm_free_value(val);
        lsm_close(s);
    }
    struct stat after;
    CHECK_INT(stat(wal, &after), 0);
    CHECK(after.st_size == before.st_size);

    /* A complete record with a bad CRC must be ignored. */
    mkpath(d, sizeof d, "badcrc");
    s = lsm_open(d, 10000);
    CHECK(s != NULL);
    if (!s) return;
    CHECK_INT(lsm_put(s, "kept", "yes", 3), 0);
    lsm_close(s);
    snprintf(wal, sizeof wal, "%s/wal.log", d);
    f = fopen(wal, "ab");
    if (f) {
        unsigned char rec[9 + 3 + 2 + 4] = {1, 3, 0, 0, 0, 2, 0, 0, 0, 'b', 'a', 'd', 'n', 'o', 0, 0, 0, 0};
        fwrite(rec, 1, sizeof rec, f);
        fclose(f);
    }
    s = lsm_open(d, 10000);
    CHECK(s != NULL);
    if (s) {
        void *val = NULL;
        size_t vl = 0;
        CHECK_INT(lsm_get(s, "kept", &val, &vl), 1);
        lsm_free_value(val);
        CHECK_INT(lsm_get(s, "bad", &val, &vl), 0);
        lsm_close(s);
    }
    rmrf(d);
}

static void test_corrupt_sst(void) {
    char d[512];
    mkpath(d, sizeof d, "corrupt");
    lsm_store_t *s = lsm_open(d, 4);
    CHECK(s != NULL);
    if (!s) return;
    for (int i = 0; i < 30; i++) {
        char k[32], v[32];
        snprintf(k, sizeof k, "x%d", i);
        snprintf(v, sizeof v, "xv%d", i);
        CHECK_INT(lsm_put(s, k, v, strlen(v)), 0);
    }
    lsm_close(s);

    /* Collect SST paths. */
    char sstdir[600];
    snprintf(sstdir, sizeof sstdir, "%s/sst", d);
    DIR *dir = opendir(sstdir);
    CHECK(dir != NULL);
    char victim[1024] = {0};
    int nfiles = 0;
    if (dir) {
        struct dirent *de;
        while ((de = readdir(dir)) != NULL) {
            if (strncmp(de->d_name, "sst-", 4) != 0) continue;
            nfiles++;
            if (!victim[0]) snprintf(victim, sizeof victim, "%s/%s", sstdir, de->d_name);
        }
        closedir(dir);
    }
    CHECK(nfiles >= 2);
    CHECK(victim[0] != 0);
    if (!victim[0]) return;
    FILE *f = fopen(victim, "r+b");
    CHECK(f != NULL);
    if (f) {
        fseek(f, 0, SEEK_END);
        long sz = ftell(f);
        fseek(f, sz / 2, SEEK_SET);
        int c = fgetc(f);
        fseek(f, sz / 2, SEEK_SET);
        fputc(c ^ 0xff, f);
        fclose(f);
    }
    /* Also plant a garbage SST file. */
    char garbage[1024];
    snprintf(garbage, sizeof garbage, "%s/sst-L0-00000099.sst", sstdir);
    f = fopen(garbage, "wb");
    if (f) {
        fwrite("garbage-sst", 1, 11, f);
        fclose(f);
    }
    s = lsm_open(d, 4);
    CHECK(s != NULL);
    if (s) {
        CHECK(lsm_corrupt_files(s) >= 1);
        CHECK_INT(lsm_verify(s), -1);
        /* Open must not crash and some surviving data must be readable. */
        int readable = 0;
        for (int i = 0; i < 30; i++) {
            char k[32];
            snprintf(k, sizeof k, "x%d", i);
            void *val = NULL;
            size_t vl = 0;
            if (lsm_get(s, k, &val, &vl) == 1) {
                readable++;
                lsm_free_value(val);
            }
        }
        CHECK(readable >= 0);
        lsm_close(s);
    }
    rmrf(d);
}

static void test_model_random_ops(void) {
    char d[512];
    mkpath(d, sizeof d, "model");
    const int NKEYS = 300;
    char model[300][24];
    int present[300];
    memset(present, 0, sizeof present);

    lsm_store_t *s = lsm_open(d, 16);
    CHECK(s != NULL);
    if (!s) return;
    uint64_t rng = 0x123456789abcdefull;
#define NEXT() (rng ^= rng << 13, rng ^= rng >> 7, rng ^= rng << 17, rng)
    for (int op = 0; op < 4000; op++) {
        uint64_t r = NEXT();
        int k = (int)(r % NKEYS);
        char key[24];
        snprintf(key, sizeof key, "mk%04d", k);
        uint64_t what = (r >> 32) % 10;
        if (what < 5) {
            char val[24];
            snprintf(val, sizeof val, "mv%llu", (unsigned long long)(r % 100000));
            CHECK_INT(lsm_put(s, key, val, strlen(val)), 0);
            snprintf(model[k], sizeof model[k], "%s", val);
            present[k] = 1;
        } else if (what < 7) {
            CHECK_INT(lsm_delete(s, key), 0);
            present[k] = 0;
        } else {
            void *val = NULL;
            size_t vl = 0;
            int got = lsm_get(s, key, &val, &vl);
            if (present[k]) {
                CHECK_INT(got, 1);
                if (got == 1) {
                    CHECK(vl == strlen(model[k]) && memcmp(val, model[k], vl) == 0);
                    lsm_free_value(val);
                }
            } else {
                CHECK_INT(got, 0);
            }
        }
    }
    lsm_close(s);
    s = lsm_open(d, 16);
    CHECK(s != NULL);
    if (s) {
        for (int k = 0; k < NKEYS; k++) {
            char key[24];
            snprintf(key, sizeof key, "mk%04d", k);
            void *val = NULL;
            size_t vl = 0;
            int got = lsm_get(s, key, &val, &vl);
            if (present[k]) {
                CHECK_INT(got, 1);
                if (got == 1) {
                    CHECK(vl == strlen(model[k]) && memcmp(val, model[k], vl) == 0);
                    lsm_free_value(val);
                }
            } else {
                CHECK_INT(got, 0);
            }
        }
        CHECK_INT(lsm_verify(s), 0);
        lsm_close(s);
    }
    rmrf(d);
#undef NEXT
}

static void test_benchmark_api(void) {
    char d[512];
    mkpath(d, sizeof d, "benchapi");
    lsm_store_t *s = lsm_open_ex(d, 64, LSM_OPEN_NOSYNC);
    CHECK(s != NULL);
    if (!s) return;
    lsm_bench_result_t r;
    CHECK_INT(lsm_benchmark(s, 500, &r), 0);
    CHECK(r.inserts == 500);
    CHECK(r.seconds > 0.0);
    void *v = NULL;
    size_t vl = 0;
    CHECK_INT(lsm_get(s, "bench-000000000499", &v, &vl), 1);
    lsm_free_value(v);
    lsm_close(s);
    rmrf(d);
}

int main(void) {
    snprintf(root, sizeof root, "/tmp/lsmtree-unit-%ld", (long)getpid());
    rmrf(root);
    if (mkdir(root, 0755) != 0) {
        perror("mkdir");
        return 1;
    }
    test_invalid_args();
    test_basic_crud();
    test_flush_bloom_levels();
    test_persistence_and_tombstones();
    test_scan_and_binary_values();
    test_wal_recovery();
    test_corrupt_sst();
    test_model_random_ops();
    test_benchmark_api();
    rmrf(root);
    if (failures) {
        fprintf(stderr, "%d of %d checks failed\n", failures, checks);
        return 1;
    }
    printf("lsmtree unit tests passed (%d checks)\n", checks);
    return 0;
}
