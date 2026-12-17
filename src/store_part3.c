        fread(&vl,4,1,f);
        fread(&flags,1,1,f);
        char *key=xmalloc(kl+1);
        fread(key,1,kl,f); key[kl]=0;
        /* skip value */
        if(vl) fseek(f,vl,SEEK_CUR);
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
    if(!d) return;
    struct dirent *de;
    /* collect names */
    char **names=NULL; size_t n=0,cap=0;
    while((de=readdir(d))){
        if(strncmp(de->d_name,"sst-",4)!=0) continue;
        if(cap==n){cap=cap?cap*2:16; names=realloc(names,cap*sizeof(char*));}
        char *p; asprintf(&p,"%s/%s",s->sst_dir,de->d_name);
        names[n++]=p;
    }
    closedir(d);
    /* sort names */
    for(size_t i=0;i<n;i++) for(size_t j=i+1;j<n;j++) if(strcmp(names[i],names[j])>0){char*t=names[i];names[i]=names[j];names[j]=t;}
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
        ssize_t r=read(fd,buf+off,sz-off);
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
        if(c==crc32(buf+i,9+kl+vl)){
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
        /* if not consumed? break */
    }
    free(buf);
}

lsm_store_t *lsm_open(const char *dir, size_t memtable_limit){
    lsm_store_t *s=calloc(1,sizeof(*s));
    s->dir=xstrdup(dir);
    ensure_dir(dir);
    char *p; asprintf(&p,"%s/wal",dir); s->wal_path=p;
    asprintf(&p,"%s/sst",dir); s->sst_dir=p;
    ensure_dir(s->sst_dir);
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
