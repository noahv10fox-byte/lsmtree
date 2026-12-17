#define _GNU_SOURCE
#include "lsm_internal.h"

#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#define WAL_MAX_KEY (1u << 20)
#define WAL_MAX_VAL (64u << 20)

int wal_open(wal_t *w, const char *path, int sync) {
    memset(w, 0, sizeof(*w));
    w->fd = -1;
    w->path = strdup(path);
    if (!w->path) return -1;
    w->sync = sync;
    w->fd = open(path, O_WRONLY | O_CREAT | O_APPEND, 0644);
    if (w->fd < 0) {
        free(w->path);
        w->path = NULL;
        return -1;
    }
    return 0;
}

void wal_close(wal_t *w) {
    if (w->fd >= 0) close(w->fd);
    w->fd = -1;
    free(w->path);
    w->path = NULL;
}

int wal_append(wal_t *w, uint8_t type, const char *key, uint32_t klen,
               const unsigned char *val, uint32_t vlen) {
    if (w->fd < 0) return -1;
    size_t rec = 9u + (size_t)klen + (size_t)vlen + 4u;
    unsigned char *buf = malloc(rec);
    if (!buf) return -1;
    buf[0] = type;
    put_u32(buf + 1, klen);
    put_u32(buf + 5, vlen);
    memcpy(buf + 9, key, klen);
    if (vlen) memcpy(buf + 9 + klen, val, vlen);
    put_u32(buf + 9 + klen + vlen, lsm_crc32(buf, 9u + klen + vlen));
    int r = lsm_write_all(w->fd, buf, rec);
    free(buf);
    if (r != 0) return -1;
    if (w->sync && fsync(w->fd) != 0) return -1;
    return 0;
}

int wal_replay(wal_t *w, wal_replay_cb cb, void *ctx, uint64_t *good_end, int *truncated) {
    if (good_end) *good_end = 0;
    if (truncated) *truncated = 0;
    struct stat st;
    if (fstat(w->fd, &st) != 0) return -1;
    size_t size = (size_t)st.st_size;
    if (size == 0) return 0;
    int rfd = open(w->path, O_RDONLY);
    if (rfd < 0) return -1;
    unsigned char *buf = malloc(size);
    if (!buf) {
        close(rfd);
        return -1;
    }
    size_t off = 0;
    while (off < size) {
        ssize_t r = read(rfd, buf + off, size - off);
        if (r < 0) {
            if (errno == EINTR) continue;
            free(buf);
            close(rfd);
            return -1;
        }
        if (r == 0) break;
        off += (size_t)r;
    }
    close(rfd);
    if (off != size) {
        free(buf);
        return -1;
    }

    size_t pos = 0;
    size_t good = 0;
    int stopped_early = 0;
    while (pos < size) {
        if (size - pos < 9) {
            stopped_early = 1;
            break;
        }
        uint8_t type = buf[pos];
        uint32_t klen = get_u32(buf + pos + 1);
        uint32_t vlen = get_u32(buf + pos + 5);
        if ((type != WAL_TYPE_PUT && type != WAL_TYPE_DELETE) || klen == 0 ||
            klen > WAL_MAX_KEY || vlen > WAL_MAX_VAL) {
            stopped_early = 1;
            break;
        }
        size_t rec = 9u + (size_t)klen + (size_t)vlen + 4u;
        if (rec > size - pos) {
            stopped_early = 1;
            break;
        }
        uint32_t want = get_u32(buf + pos + 9 + klen + vlen);
        if (want != lsm_crc32(buf + pos, 9u + klen + vlen)) {
            stopped_early = 1;
            break;
        }
        const unsigned char *val = vlen ? buf + pos + 9 + klen : NULL;
        if (cb && cb(ctx, type, (const char *)buf + pos + 9, klen, val, vlen) != 0) {
            stopped_early = 1;
            break;
        }
        pos += rec;
        good = pos;
    }
    free(buf);
    if (good_end) *good_end = (uint64_t)good;
    if (good < size) {
        if (truncated) *truncated = 1;
        if (ftruncate(w->fd, (off_t)good) != 0) return -1;
        if (stopped_early && w->sync) fsync(w->fd);
    }
    return 0;
}

int wal_reset(wal_t *w) {
    if (w->fd < 0) return -1;
    if (ftruncate(w->fd, 0) != 0) return -1;
    if (lseek(w->fd, 0, SEEK_END) < 0) return -1;
    if (w->sync && fsync(w->fd) != 0) return -1;
    return 0;
}
