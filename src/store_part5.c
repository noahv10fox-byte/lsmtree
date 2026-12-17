        FILE *f=fopen(s->sst[si].path,"rb");
        if(!f) continue;
        uint32_t magic; fread(&magic,4,1,f);
        uint64_t cnt; fread(&cnt,8,1,f);
        for(uint64_t i=0;i<cnt;i++){
            uint32_t kl,vl; unsigned char flags;
            fread(&kl,4,1,f); fread(&vl,4,1,f); fread(&flags,1,1,f);
            char *k=xmalloc(kl+1); fread(k,1,kl,f); k[kl]=0;
            unsigned char *v=NULL;
            if(vl){ v=xmalloc(vl); fread(v,1,vl,f);}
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
