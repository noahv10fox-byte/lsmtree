#define _GNU_SOURCE
#include "lsmtree.h"

#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/time.h>
#include <time.h>
#include <unistd.h>

#define WAL_MAGIC 0x4c534d57u
#define SST_MAGIC 0x53535431u

typedef struct {
    char *key;
    unsigned char *val;
    size_t vlen;
    int deleted;
} entry_t;

typedef struct {
    char *path;
    unsigned char *bloom;
    size_t bloom_bytes;
    uint64_t count;
} sst_t;

struct lsm_store {
    char *dir;
    char *wal_path;
    char *sst_dir;
    size_t mem_limit;
    entry_t *mem;
    size_t nmem, capmem;
    sst_t *sst;
    size_t nsst, capssst;
};

static void *xmalloc(size_t n){ void *p=malloc(n); if(!p){perror("malloc");exit(1);} return p; }
static char *xstrdup(const char *s){ size_t n=strlen(s)+1; char *p=xmalloc(n); memcpy(p,s,n); return p; }

static uint32_t crc32(const unsigned char *data, size_t n){
    uint32_t c=0xffffffffu;
    for(size_t i=0;i<n;i++){
        c ^= data[i];
        for(int k=0;k<8;k++) c = (c>>1) ^ (0xEDB88320u & (-(int)(c&1)));
    }
    return c ^ 0xffffffffu;
}

static int ensure_dir(const char *p){
    struct stat st;
    if(stat(p,&st)==0) return S_ISDIR(st.st_mode)?0:-1;
    if(mkdir(p,0755)!=0 && errno!=EEXIST) return -1;
    return 0;
}

static void mem_grow(lsm_store_t *s){
    if(s->nmem==s->capmem){
        s->capmem = s->capmem? s->capmem*2 : 64;
        s->mem = realloc(s->mem, s->capmem*sizeof(entry_t));
    }
}

static int entry_cmp(const void *a, const void *b){
    const entry_t *x=a; const entry_t *y=b;
    return strcmp(x->key, y->key);
}

static void free_entry(entry_t *e){
    free(e->key); free(e->val);
}

static int wal_append(lsm_store_t *s, int type, const char *key, const void *val, size_t vlen){
    int fd=open(s->wal_path, O_WRONLY|O_CREAT|O_APPEND,0644);
    if(fd<0) return -1;
    uint32_t kl=strlen(key);
    unsigned char hdr[1+4+4];
    hdr[0]=type;
    memcpy(hdr+1,&kl,4); memcpy(hdr+5,&vlen,4);
    size_t rec=1+4+4+kl+vlen+4;
    unsigned char *buf=xmalloc(rec);
    memcpy(buf,hdr,9);
    memcpy(buf+9,key,kl);
    if(vlen) memcpy(buf+9+kl,val,vlen);
    uint32_t c=crc32(buf,9+kl+vlen);
    memcpy(buf+9+kl+vlen,&c,4);
    ssize_t w=write(fd,buf,rec);
    fsync(fd);
    close(fd);
    free(buf);
    return (w==(ssize_t)rec)?0:-1;
}

static sst_t *sst_create(lsm_store_t *s){
    if(s->nsst==s->capssst){
        s->capssst = s->capssst? s->capssst*2 : 8;
        s->sst = realloc(s->sst, s->capssst*sizeof(sst_t));
    }
    sst_t *t=&s->sst[s->nsst++];
    memset(t,0,sizeof(*t));
    return t;
}

static char *sst_path_new(lsm_store_t *s){
    static uint64_t counter=0;
    counter++;
    char *p;
    asprintf(&p,"%s/sst-%08llu.sst", s->sst_dir, (unsigned long long)counter);
    return p;
}

static void bloom_add(sst_t *t, const char *key){
    if(!t->bloom) return;
    uint32_t h=crc32((const unsigned char*)key,strlen(key));
    size_t idx=(h/8)%t->bloom_bytes;
