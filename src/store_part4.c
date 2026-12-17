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
    if(wal_append(s,2,key,NULL,0)!=0) return -1;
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
        *value=malloc(res->vlen?res->vlen:1);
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
        uint32_t kl,vl; unsigned char flags;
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
        if(sst_get(&s->sst[i],key,&vv,&vvlen,&d)){
            if(d) return 0;
            *value=vv; *vlen=vvlen; return 1;
        }
    }
    return 0;
}

int lsm_delete_check(lsm_store_t *s){ return 0; }

int lsm_compact(lsm_store_t *s){
    /* flush memtable first */
    if(s->nmem>0) flush_memtable(s);
    /* collect all entries from sstables */
    /* Simple: rebuild one sst from all, keeping latest and dropping tombstones */
    size_t cap=1024, n=0;
    entry_t *all=xmalloc(cap*sizeof(entry_t));
    for(size_t si=0;si<s->nsst;si++){
