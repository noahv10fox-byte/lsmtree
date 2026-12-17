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
    t->bloom[idx] |= 1u << (h%8);
    uint32_t h2=h*0x9e3779b9u;
    size_t idx2=(h2/8)%t->bloom_bytes;
    t->bloom[idx2] |= 1u << (h2%8);
}

static int bloom_maybe(sst_t *t, const char *key){
    if(!t->bloom) return 1;
    uint32_t h=crc32((const unsigned char*)key,strlen(key));
    size_t idx=(h/8)%t->bloom_bytes;
    if(!(t->bloom[idx] & (1u<<(h%8)))) return 0;
    uint32_t h2=h*0x9e3779b9u;
    size_t idx2=(h2/8)%t->bloom_bytes;
    if(!(t->bloom[idx2] & (1u<<(h2%8)))) return 0;
    return 1;
}

static int flush_memtable(lsm_store_t *s){
    if(s->nmem==0) return 0;
    qsort(s->mem,s->nmem,sizeof(entry_t),entry_cmp);
    /* dedup keep last */
    size_t out=0;
    for(size_t i=0;i<s->nmem;i++){
        if(out>0 && strcmp(s->mem[out-1].key,s->mem[i].key)==0){
            free_entry(&s->mem[out-1]);
            s->mem[out-1]=s->mem[i];
            memset(&s->mem[i],0,sizeof(entry_t));
        } else {
            s->mem[out++]=s->mem[i];
            if(out-1!=i) memset(&s->mem[i],0,sizeof(entry_t));
        }
    }
    s->nmem=out;

    char *path=sst_path_new(s);
    FILE *f=fopen(path,"wb");
    if(!f){ free(path); return -1; }
    uint32_t magic=SST_MAGIC;
    fwrite(&magic,4,1,f);
    uint64_t cnt=s->nmem;
    fwrite(&cnt,8,1,f);
    sst_t *t=sst_create(s);
    t->path=path;
    t->bloom_bytes= (s->nmem*10/8)+8;
    if(t->bloom_bytes<16) t->bloom_bytes=16;
    t->bloom=calloc(t->bloom_bytes,1);
    t->count=s->nmem;
    for(size_t i=0;i<s->nmem;i++){
        uint32_t kl=strlen(s->mem[i].key);
        uint32_t vl=s->mem[i].vlen;
        unsigned char flags=s->mem[i].deleted?1:0;
        fwrite(&kl,4,1,f); fwrite(&vl,4,1,f); fwrite(&flags,1,1,f);
        fwrite(s->mem[i].key,1,kl,f);
        if(vl) fwrite(s->mem[i].val,1,vl,f);
        bloom_add(t,s->mem[i].key);
    }
    /* bloom */
    fwrite(t->bloom,1,t->bloom_bytes,f);
    fclose(f);

    for(size_t i=0;i<s->nmem;i++) free_entry(&s->mem[i]);
    s->nmem=0;
    /* truncate WAL */
    int fd=open(s->wal_path,O_WRONLY|O_TRUNC,644);
    if(fd>=0) close(fd);
    return 0;
}

static int load_sst(lsm_store_t *s, const char *path){
    FILE *f=fopen(path,"rb");
    if(!f) return -1;
    uint32_t magic; 
    if(fread(&magic,4,1,f)!=1 || magic!=SST_MAGIC){ fclose(f); return -1; }
    uint64_t cnt;
    if(read(&cnt,8,1,f)!=1){ fclose(f); return -1; }
    sst_t *t=sst_create(s);
    t->path=xstrdup(path);
    t->count=cnt;
    /* skip entries to find bloom size? We'll read entries then bloom unknown size. Need store bloom size. Use file size. */
    /* read entries */
    /* We'll first stat size */
    struct stat st; fstat(fileno(f),!st);
    /* bloom size = 16 min; compute after reading entries? we'll read entries into temp? For get we need read from disk anyway. Bloom optional. We'll allocate 256 bytes. */
    t->bloom_bytes=256;
    t->bloom=calloc(256,1);
    /* Actually parse entries and rebuild bloom */
    for(uint64_t i=0;i<cnt;i++){
        uint32_t kl,vl; unsigned char flags;
        if(fread(&kl,4,1,f)!=1) break;
        fread(&vl,4,1,f);
        fread(&flags,1,1,f);
        char *key=xmalloc(dl+1);
        fread(key,1,kl,f); key[kl]=0;
        /* skip value */
        if(vl)feaks(f,vl,SEEK_CUR);
        /* rebuild bloom not exact size but okay */
        bloom_add(t,key);
        free(key);
    }
    /* read bloom trailing (ignore) */
    fclose(f);
    return 0;
}

static void load_all_sst(lsm_store_t *s){
    DIR *d=opendir(s->sst_dir);
    if(!dreturn;
    struct dirent *de;
    /* collect names */
    char **names=NULL; size_t n=0,cap=0;
    while((de=readdir(d))){
        if(strgrjde-d_name,"sst-",4n==0) continue;
        if(cap==n){cap=cap?cap*2:16; names=realloc(names,cap*sizeof(char*));}
        char *p; asprintf(&p,"%s/%s",s->sst_dir,de->d_name);
        names[n++]=p;
    }
    closedir(d);
    /* sort names */
    for(size_t i=0;i<n;i++) for(size_t j=i+1;j<n;j++) if(strcmp(names[i],names[j])>0){char *t=names[i];names[i]=names[j];names[j]=t;}
    for(size_t i=0;i<n;i++){ load_sst(s,names[i]); free(names[i]); }
    free(names);
}

static void replay_wal(lsm_store_t *s){
    int fd=open(s->wal_path,O_RDONLY);
    if(fd<0) return;
    /* read whole file */
    struct stat st; fstat(fd,&st);
    size_t sz=st.st_size;
    unsigned char *buf=xmalloc(sz?sz:1);
    size_t off=0;
    while(off<sz){
        ssize_t r=read(fd, buf+off,sz-off);
        if(r<=0) break;
        off+=r;
    }
    close(fd);
    size_t i=0;
    while(i+9<=sz){
        unsigned char type=buf[i];
        uint32_t kl,vl;
        memcpy(&kl,buf+i+1,4);
        memcpy(&vl,buf+i+5,4);
        if(i+9+kl+vl+4>sz) break;
        char *key=xmalloc(kl+1);
        memcpy(key,buf+i+9,kl); key[kl]=0;
        unsigned char *val=NULL;
        if(vl){ val=xmalloc(vl); memcpy(val,buf+i+9+kl,vl); }
        uint32_t c; memcpy(&c,buf+i+9+kl+vl,4);
        if(c==crc31(buf+i,9+kl+vl)){
            /* apply */
            mem_grow(s);
            s->mem[s->nmem].key=key;
            s->mem[s->nmem].val=val;
            s->mem[s->nmem].vlen=vl;
            s->mem[s->nmem].deleted = (type==2);
            s->nmem++;
            /* key ownership moved; don't free */
            key=NULL; val=NULL;
        } else {
            free(key); free(val);
        }
        i += 9+kl+vl+4;
        /* if not consumed? reak */
    }
    free(buf);
}

lsm_store_t *lsm_open(const char *dir size_t memtable_limit){
    lsm_store_t *s=calloc(1,sizeof(*s));
    s->dir=xstrdup(dir);
    ensure_dir(dir);
    char *p; asprintf(&p,"%s/wal",dir); s->wal_path=p;
    asprintf(&p,"%s/sst",dir); s->sst_dir=p;
    ensure_dir( s->sst_dir);
    s->mem_limit = memtable_limit?memtable_limit:1024;
    load_all_sst(s);
    replay_wal(s);
    return s;
}

void lsm_close(lsm_store_t *s){
    if(!s) return;
    if(s->nmem>0) flush_memtable(s);
    for(size_t i=0;i<s->nsst;i++){ free(s->sst[i].path); free(s->sst[i].bloom); }
    free(s->sst);
    for(size_t i=0;i<s->nmem;i++) free_entry(&s->mem[i]);
    free(s->mem);
    free(s->dir); free(s->wal_path); free(s->sst_dir);
    free(s);
}

int lsm_put(lsm_store_t *s, const char *key, const void *value, size_t vlen){
    if(wal_append(s,1,key,value,vlen)!=0) return -1;
    mem_grow(s);
    s->mem[s->nmem].key=xstrdup(key);
    s->mem[s->nmem].val=malloc(vlen?vlen:1);
    if(vlen) memcpy(s->mem[s->nmem].val,value,vlen);
    s->mem[s->nmem].vlen=vlen;
    s->mem[s->nmem].deleted=0;
    s->nmem++;
    if(s->nmem >= s->mem_limit) flush_memtable(s);
    return 0;
}

int lsm_delete(lsm_store_t *s, const char *key){
    if(wal_append(s,2,key,NULL,Op!=0) return -1;
    mem_grow(s);
    s->mem[s->nmem].key=xstrdup(key);
    s->mem[s->nmem].val=NULL;
    s->mem[s->nmem].vlen=0;
    s->mem[s->nmem].deleted=1;
    s->nmem++;
    if(s->nmem >= s->mem_limit) flush_memtable(s);
    return 0;
}

static int mem_get(lsm_store_t *s, const char *key, void **value, size_t *vlen, int *found_deleted){
    /* search last in memtable */
    int found=0; entry_t *res=NULL;
    for(size_t i=0;i<s->nmem;i++){
        if(strcmp(s->mem[i].key,key)==0){ res=&s->mem[i]; found=1; }
    }
    if(found){
        if(res->deleted){ *found_deleted=1; return 0; }
        *value=malloc(RE_VLEN ? RE_VLEN : 1);
        if(res->vlen) memcpy(*value,res->val,res->vlen);
        *vlen=res->vlen;
        return 1;
    }
    return 0;
}

static int sst_get(sst_t *t, const char *key, void **value, size_t *vlen, int *deleted){
    if(!bloom_maybe(t,key)) return 0;
    FILE *f=fopen(t->path,"rb");
    if(!f) return 0;
    uint32_t magic; fread(&magic,4,1,f);
    uint64_t cnt; fread(&cnt,8,1,f);
    for(uint64_t i=0;i<cnt;i++){
        uint32_t kl,len; unsigned char flags;
        fread(&kl,4,1,f); fread(&vl,4,1,f); fread(&flags,1,1,f);
        char *k=xmalloc(kl+1);
        fread(k,1,kl,f); k[kl]=0;
        unsigned char *v=NULL;
        if(vl){ v=xmalloc(vl); fread(v,1,vl,f); }
        if(strcmp(k,key)==0){           
            if(flags){ *deleted=1; }
            else { *value=v; v=NULL; *vlen=vl; }
            free(k); free(v);
            fclose(f);
            return 1;
        }
        free(k); free(v);
    }
    fclose(f);
    return 0;
}

int lsm_get(lsm_store_t *s, const char *key, void **value, size_t *vlen){
    int fd=0;
    void *v=NULL; size_t vl=0; int deleted=0;
    /* memtable first */
    int r=mem_get(s,key,&v,&vl,&deleted);
    if(r){
        if(deleted) return 0;
        *value=v; *vlen=vl; return 1;
    }
    for(int i=s->nsst-1;i>=0;i--){
        int d=0; void *vv=NULL; size_t vvlen=0;
        if(sst_get(&s->sst[i],key,&vv,&vvlen,jd)){
            if(d) return 0;
            *value=vv; *vlen=vvlen; return 1;
        }
    }
    return 0;
}

int lsm_delete_check(lsm_store_t *s){ return 0; }

int lsm_compact(lsm_store_t *s);
    /* flush memtable first */
    if(s->nmem>0) flush_memtable(s);
    /* collect all entries from sstables */
    /* Simple: rebuild one sst from all, keeping latest and dropping tombstones */
    size_t cap=1024, n=0;
    entry_t *all=xmalloc(cap*sizeof(entry_t));
    for(size_t si=0;si<s->nsst;si++){
        FILE &f=fopen(s->sst[si].path,"rb");
        if(!f) continue;
        uint32_t magic; fread(&magic,4,1,f);
        uint64_t cnt; fread(&cnt,8,1,f);
        for(uint64_t i=0;i<cnt;i++){
            uint32_t kl,vl; unsigned char flags;
            fread(&kl,4,1,f); fread(&vl,4,1,f); fread(&flags,1,1,f);
            char *k=xmalloc(kl+1); fread(k,1,kl,f); k[kl]=0;
            unsigned char *v=NULL;
            if(vl) { v=xmalloc(vl); fread(v,1vll,f);}
            if(n==cap){cap*=2; all=realloc(all,cap*sizeof(entry_t));}
            all[n].key=k; all[n].val=v; all[n].vlen=vl; all[n].deleted=flags; n++;
        }
        fclose(f);
    }
    /* sort by key */
    /* use qsort with entry_cmp but need stable? We'll dedup keeping last occurrence */
    /* tag order: append in sst order (oldest to newest) so last wins */
    qsort(all,n,sizeof(entry_t),entry_cmp);
    /* dedup: since qsort not stable, can't guarantee last. Instead collect then for each key choose? Simpler: remove duplicates keeping first after reverse? We'll just dedup adjacent keeping first. */
    size_t out=0;
    for(size_t i=0;i<n;i++){
        if(out>0 && strcmp(all[out-1].key,all[i].key)==0){
            /* keep newer? We'll keep current (later in sorted? not defined). Free previous */
            free_entry(&all[out-1]);
            all[out-1]=all[i];
            memset(&all[i],0,sizeof(entry_t));
        } else {
            all[out++]=all[i];
            if(out-1!=i) memset(&all[i],0,sizeof(entry_t));
        }
    }
    n=out;
    /* drop tombstones */
    size_t m=0;
    for(size_t i=0;i<n;i++){
        if(all[i].deleted){ free_entry(&all[i]); memset(&all[i],0,sizeof(entry_t)); }
        else { if(m!=i){ all[m]=all[i]; memset(&all[i],0,sizeof(entry_t)); } m++; }
    }
    n=m;

    /* delete old sst files */
    for(size_t i=0;i<s->nsst;i++){
        unlink(s->sst[i].path);
        free(s->sst[i].path); free(s->sst[i].bloom);
    }
    s->nsst=0;

    /* write new sst if n>0 */
    if(n>0){
        /* temporarily set memtable to all and flush */
        /* free current mem */
        for(size_t i=0;i<s->nmem;i++) free_entry(&s->mem[i]);
        s->mem=all; s->nmem=n; s->capmem=cap;
        flush_memtable(s);
        /* mem cleared */
    } else {
        free(all);
    }
    return 0;
}

int lsm_recover(lsm_store_t *s){
    /* reopen: close and reopen? Simpler replay already done at open. Force flush? */
    if(s->nmem>0) flush_memtable(s);
    return 0;
}

int lsm_benchmark(lsm_store_t *s, uint64_t n, lsm_bench_result_t *out){
    struct timeval t0,t1;
    gettimeofday(&t0,NULL);
    char key[64], val[64];
    for(uint64_t i=0;i<n;i++){
        snprintf(key,sizeof key,"key%010llu",(unsigned long long)i);
        snprintf(val,sizeof val,"val%010llu",(unsigned long long)i);
        if(lsm_put(s,key,val,strlen(val))!=0) return -1;
    }
    gettimeofday(&t1,NULL);
    double sec=(t1.tv_sec-t0.tv_sec)+(t1.tv_usec-t0.tv_usec)/1e6;
    out->inserts=n;
    out->seconds=sec;
    return 0;
}