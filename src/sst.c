#define _GNU_SOURCE
#include "lsm_internal.h"

#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#define SST_MAGIC "LSMSST02"
#define SST_HDR_SIZE 44u
#define SST_INDEX_STRIDE 8u
#define SST_MAX_FILE (512u * 1024u * 1024u)

typedef struct {
    unsigned char *p;
    size_t len, cap;
} sbuf_t;

static int sbuf_reserve(sbuf_t *b, size_t extra) {
    if (b->len + extra <= b->cap) return 0;
    size_t cap = b->cap ? b->cap : 4096;
    while (cap < b->len + extra) {
        if (cap > (SIZE_MAX / 2)) return -1;
        cap *= 2;
    }
    unsigned char *np = realloc(b->p, cap);
    if (!np) return -1;
    b->p = np;
    b->cap = cap;
    return 0;
}

static int sbuf_append(sbuf_t *b, const void *data, size_t n) {
    if (sbuf_reserve(b, n) != 0) return -1;
    if (n) memcpy(b->p + b->len, data, n);
    b->len += n;
    return 0;
}

static int sbuf_u32(sbuf_t *b, uint32_t v) {
    unsigned char t[4];
    put_u32(t, v);
    return sbuf_append(b, t, 4);
}

static int sbuf_u64(sbuf_t *b, uint64_t v) {
    unsigned char t[8];
    put_u64(t, v);
    return sbuf_append(b, t, 8);
}

static int pread_full(int fd, void *buf, size_t n, uint64_t off) {
    unsigned char *p = buf;
    size_t done = 0;
    while (done < n) {
        ssize_t r = pread(fd, p + done, n - done, (off_t)(off + done));
        if (r < 0) {
            if (errno == EINTR) continue;
            return -1;
        }
        if (r == 0) return -1;
        done += (size_t)r;
    }
    return 0;
}

int sst_write(const char *path, int level, const sst_item_t *items, size_t n, sst_t *out) {
    if (n == 0 || level < 0 || level >= LSM_NUM_LEVELS) return -1;
    uint32_t stride = SST_INDEX_STRIDE;
    size_t nindex = (n + stride - 1) / stride;
    bloom_t bloom;
    bloom_build(&bloom, n);
    if (!bloom.bits) return -1;
    for (size_t i = 0; i < n; i++) bloom_add(&bloom, items[i].key, items[i].klen);

    size_t index_size = 0;
    for (size_t i = 0; i < n; i += stride) index_size += 4u + items[i].klen + 8u;
    uint64_t data_off = (uint64_t)SST_HDR_SIZE + bloom.nbytes + index_size;

    sbuf_t b;
    memset(&b, 0, sizeof(b));
    unsigned char zero[SST_HDR_SIZE];
    memset(zero, 0, sizeof(zero));
    if (sbuf_append(&b, zero, sizeof(zero)) != 0 ||
        sbuf_append(&b, bloom.bits, bloom.nbytes) != 0) {
        free(b.p);
        bloom_free(&bloom);
        return -1;
    }
    uint64_t off = data_off;
    for (size_t i = 0; i < n; i++) {
        if (i % stride == 0) {
            if (sbuf_u32(&b, items[i].klen) != 0 ||
                sbuf_append(&b, items[i].key, items[i].klen) != 0 ||
                sbuf_u64(&b, off) != 0) {
                free(b.p);
                bloom_free(&bloom);
                return -1;
            }
        }
        off += 9u + (uint64_t)items[i].klen + (uint64_t)items[i].vlen;
    }
    if (b.len != (size_t)data_off) {
        free(b.p);
        bloom_free(&bloom);
        return -1;
    }
    for (size_t i = 0; i < n; i++) {
        unsigned char flags = items[i].deleted ? 1 : 0;
        unsigned char hdr[9];
        hdr[0] = flags;
        put_u32(hdr + 1, items[i].klen);
        put_u32(hdr + 5, items[i].vlen);
        if (sbuf_append(&b, hdr, 9) != 0 ||
            sbuf_append(&b, items[i].key, items[i].klen) != 0 ||
            (items[i].vlen && sbuf_append(&b, items[i].val, items[i].vlen) != 0)) {
            free(b.p);
            bloom_free(&bloom);
            return -1;
        }
    }
    memcpy(b.p, SST_MAGIC, 8);
    put_u32(b.p + 8, (uint32_t)level);
    put_u64(b.p + 12, (uint64_t)n);
    put_u64(b.p + 20, data_off);
    put_u32(b.p + 28, (uint32_t)bloom.nbytes);
    put_u32(b.p + 32, bloom.probes);
    put_u32(b.p + 36, (uint32_t)nindex);
    put_u32(b.p + 40, stride);
    bloom_free(&bloom);

    uint32_t crc = lsm_crc32(b.p, b.len);
    if (sbuf_u32(&b, crc) != 0) {
        free(b.p);
        return -1;
    }

    char *tmp = NULL;
    if (asprintf(&tmp, "%s.tmp", path) < 0) {
        free(b.p);
        return -1;
    }
    int fd = open(tmp, O_WRONLY | O_CREAT | O_TRUNC, 0644);
    if (fd < 0) {
        free(tmp);
        free(b.p);
        return -1;
    }
    int rc = lsm_write_all(fd, b.p, b.len);
    if (rc == 0 && fsync(fd) != 0) rc = -1;
    close(fd);
    free(b.p);
    if (rc == 0 && rename(tmp, path) != 0) rc = -1;
    if (rc == 0) {
        char *slash = strrchr(path, '/');
        if (slash) {
            char *dir = strndup(path, (size_t)(slash - path));
            if (dir) {
                lsm_fsync_dir(dir);
                free(dir);
            }
        }
    }
    if (rc != 0) unlink(tmp);
    free(tmp);
    if (rc != 0) return -1;
    return sst_load(path, out);
}

void sst_free(sst_t *t) {
    if (!t) return;
    free(t->path);
    for (size_t i = 0; i < t->nindex; i++) free(t->index[i].key);
    free(t->index);
    bloom_free(&t->bloom);
    memset(t, 0, sizeof(*t));
}

int sst_load(const char *path, sst_t *out) {
    memset(out, 0, sizeof(*out));
    unsigned char *buf = NULL;
    size_t len = 0;
    if (lsm_read_all(path, &buf, &len, SST_MAX_FILE) != 0) return -1;
    if (len < SST_HDR_SIZE + 4 || memcmp(buf, SST_MAGIC, 8) != 0) goto fail;
    uint32_t want_crc = get_u32(buf + len - 4);
    if (want_crc != lsm_crc32(buf, len - 4)) goto fail;

    int level = (int)get_u32(buf + 8);
    uint64_t count = get_u64(buf + 12);
    uint64_t data_off = get_u64(buf + 20);
    uint32_t bloom_bytes = get_u32(buf + 28);
    uint32_t probes = get_u32(buf + 32);
    uint32_t nindex = get_u32(buf + 36);
    uint32_t stride = get_u32(buf + 40);
    if (level < 0 || level >= LSM_NUM_LEVELS) goto fail;
    if (count == 0 || count > (1ull << 32)) goto fail;
    if (stride == 0 || stride > 1024) goto fail;
    if (probes == 0 || probes > 32) goto fail;
    if (bloom_bytes != bloom_size_for(count)) goto fail;
    if (nindex != (count + stride - 1) / stride) goto fail;
    if (data_off < SST_HDR_SIZE + bloom_bytes || data_off > len - 4) goto fail;

    size_t pos = SST_HDR_SIZE + bloom_bytes;
    sst_index_entry_t *index = calloc(nindex ? nindex : 1, sizeof(*index));
    if (!index) goto fail;
    uint64_t prev_off = 0;
    char *prev_key = NULL;
    uint32_t prev_klen = 0;
    for (uint32_t i = 0; i < nindex; i++) {
        if (pos + 4 > len - 4) goto fail_index;
        uint32_t klen = get_u32(buf + pos);
        pos += 4;
        if (klen == 0 || pos + klen + 8 > len - 4) goto fail_index;
        index[i].klen = klen;
        index[i].key = malloc(klen);
        if (!index[i].key) goto fail_index;
        memcpy(index[i].key, buf + pos, klen);
        pos += klen;
        index[i].off = get_u64(buf + pos);
        pos += 8;
        if (index[i].off < data_off || index[i].off >= len - 4) goto fail_index;
        if (i > 0) {
            if (index[i].off <= prev_off) goto fail_index;
            if (lsm_key_cmp(prev_key, prev_klen, index[i].key, klen) >= 0) goto fail_index;
        }
        prev_off = index[i].off;
        prev_key = index[i].key;
        prev_klen = klen;
    }
    if (pos != data_off) goto fail_index;

    /* Validate every data record and cross-check the sparse index. */
    size_t dpos = (size_t)data_off;
    char *last_key = NULL;
    uint32_t last_klen = 0;
    for (uint64_t i = 0; i < count; i++) {
        if (dpos + 9 > len - 4) goto fail_index;
        unsigned char flags = buf[dpos];
        uint32_t klen = get_u32(buf + dpos + 1);
        uint32_t vlen = get_u32(buf + dpos + 5);
        dpos += 9;
        if (flags > 1 || klen == 0 || klen > (1u << 20) || vlen > (64u << 20)) goto fail_index;
        if (dpos + (size_t)klen + (size_t)vlen > len - 4) goto fail_index;
        const char *key = (const char *)buf + dpos;
        if (last_key && lsm_key_cmp(last_key, last_klen, key, klen) >= 0) goto fail_index;
        if (i % stride == 0) {
            sst_index_entry_t *ie = &index[i / stride];
            if (ie->off != (uint64_t)dpos - 9u) goto fail_index;
            if (ie->klen != klen || memcmp(ie->key, key, klen) != 0) goto fail_index;
        }
        last_key = (char *)key;
        last_klen = klen;
        dpos += (size_t)klen + (size_t)vlen;
    }
    if (dpos != len - 4) goto fail_index;

    out->path = strdup(path);
    if (!out->path) goto fail_index;
    out->level = level;
    out->count = count;
    out->file_size = (uint64_t)len;
    out->data_off = data_off;
    out->stride = stride;
    out->bloom.bits = malloc(bloom_bytes);
    if (!out->bloom.bits) {
        free(out->path);
        out->path = NULL;
        goto fail_index;
    }
    memcpy(out->bloom.bits, buf + SST_HDR_SIZE, bloom_bytes);
    out->bloom.nbytes = bloom_bytes;
    out->bloom.nbits = (size_t)bloom_bytes * 8;
    out->bloom.probes = probes;
    out->index = index;
    out->nindex = nindex;
    free(buf);
    return 0;

fail_index:
    for (uint32_t i = 0; i < nindex; i++) free(index[i].key);
    free(index);
fail:
    free(buf);
    return -1;
}

int sst_get(const sst_t *t, const char *key, uint32_t klen, unsigned char **val,
            uint32_t *vlen, int *deleted) {
    if (!bloom_maybe(&t->bloom, key, klen)) return 0;
    if (t->nindex == 0) return 0;
    /* Find the last index entry whose key is <= key. */
    size_t lo = 0, hi = t->nindex;
    while (lo < hi) {
        size_t mid = lo + (hi - lo) / 2;
        if (lsm_key_cmp(t->index[mid].key, t->index[mid].klen, key, klen) <= 0)
            lo = mid + 1;
        else
            hi = mid;
    }
    if (lo == 0) return 0;
    size_t idx = lo - 1;
    uint64_t pos = t->index[idx].off;
    uint64_t remaining = t->count - (uint64_t)idx * t->stride;
    if (remaining > t->stride) remaining = t->stride;

    int fd = open(t->path, O_RDONLY);
    if (fd < 0) return -1;
    int rc = 0;
    for (uint64_t j = 0; j < remaining; j++) {
        unsigned char hdr[9];
        if (pread_full(fd, hdr, 9, pos) != 0) {
            rc = -1;
            break;
        }
        unsigned char flags = hdr[0];
        uint32_t rklen = get_u32(hdr + 1);
        uint32_t rvlen = get_u32(hdr + 5);
        if (flags > 1 || rklen == 0 || rklen > (1u << 20)) {
            rc = -1;
            break;
        }
        char *kbuf = malloc(rklen);
        if (!kbuf) {
            rc = -1;
            break;
        }
        if (pread_full(fd, kbuf, rklen, pos + 9) != 0) {
            free(kbuf);
            rc = -1;
            break;
        }
        int c = lsm_key_cmp(kbuf, rklen, key, klen);
        if (c == 0) {
            free(kbuf);
            if (flags) {
                *deleted = 1;
                *val = NULL;
                *vlen = 0;
                rc = 1;
            } else {
                unsigned char *vbuf = malloc(rvlen ? rvlen : 1);
                if (!vbuf) {
                    rc = -1;
                    break;
                }
                if (rvlen && pread_full(fd, vbuf, rvlen, pos + 9 + rklen) != 0) {
                    free(vbuf);
                    rc = -1;
                    break;
                }
                *val = vbuf;
                *vlen = rvlen;
                *deleted = 0;
                rc = 1;
            }
            break;
        }
        free(kbuf);
        if (c > 0) {
            rc = 0;
            break;
        }
        pos += 9u + rklen + rvlen;
        if (pos > t->file_size - 4) {
            rc = -1;
            break;
        }
    }
    close(fd);
    return rc;
}

int sst_iterate(const sst_t *t, sst_iter_cb cb, void *ctx) {
    int fd = open(t->path, O_RDONLY);
    if (fd < 0) return -1;
    uint64_t pos = t->data_off;
    int rc = 0;
    for (uint64_t i = 0; i < t->count; i++) {
        unsigned char hdr[9];
        if (pread_full(fd, hdr, 9, pos) != 0) {
            rc = -1;
            break;
        }
        uint32_t klen = get_u32(hdr + 1);
        uint32_t vlen = get_u32(hdr + 5);
        if (hdr[0] > 1 || klen == 0 || klen > (1u << 20) || vlen > (64u << 20) ||
            pos + 9 + klen + vlen > t->file_size - 4) {
            rc = -1;
            break;
        }
        sst_item_t it;
        memset(&it, 0, sizeof(it));
        it.klen = klen;
        it.vlen = vlen;
        it.deleted = hdr[0];
        it.key = malloc(klen);
        it.val = malloc(vlen ? vlen : 1);
        if (!it.key || !it.val) {
            free(it.key);
            free(it.val);
            rc = -1;
            break;
        }
        if (pread_full(fd, it.key, klen, pos + 9) != 0 ||
            (vlen && pread_full(fd, it.val, vlen, pos + 9 + klen) != 0)) {
            free(it.key);
            free(it.val);
            rc = -1;
            break;
        }
        int cr = cb(ctx, &it);
        free(it.key);
        free(it.val);
        if (cr != 0) break;
        pos += 9u + klen + vlen;
    }
    close(fd);
    return rc;
}

int sst_verify(const char *path) {
    sst_t t;
    if (sst_load(path, &t) != 0) return -1;
    sst_free(&t);
    return 0;
}
