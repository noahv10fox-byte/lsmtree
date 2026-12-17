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
    int fd=open(s->wal_path,O_WRONLY|O_TRUNC,0644);
    if(fd>=0) close(fd);
    return 0;
}

static int load_sst(lsm_store_t *s, const char *path){
    FILE *f=fopen(path,"rb");
    if(!f) return -1;
    uint32_t magic; 
    if(fread(&magic,4,1,f)!=1 || magic!=SST_MAGIC){ fclose(f); return -1; }
    uint64_t cnt;
    if(fread(&cnt,8,1,f)!=1){ fclose(f); return -1; }
    sst_t *t=sst_create(s);
    t->path=xstrdup(path);
    t->count=cnt;
    /* skip entries to find bloom size? We'll read entries then bloom unknown size. Need store bloom size. Use file size. */
    /* read entries */
    /* We'll first stat size */
    struct stat st; fstat(fileno(f),&st);
    /* bloom size = 16 min; compute after reading entries? We'll read entries into temp? For get we need read from disk anyway. Bloom optional. We'll allocate 256 bytes. */
    t->bloom_bytes=256;
    t->bloom=calloc(256,1);
    /* Actually parse entries and rebuild bloom */
    for(uint64_t i=0;i<cnt;i++){
        uint32_t kl,vl; unsigned char flags;
        if(fread(&kl,4,1,f)!=1) break;
