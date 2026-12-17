#include "lsmtree.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static void usage(void){
    fprintf(stderr,"usage: lsmtree <dir> put <key> <value>\n");
    fprintf(stderr,"       lsmtree <dir> get <key>\n");
    fprintf(stderr,"       lsmtree <dir> delete <key>\n");
    fprintf(stderr,"       lsmtree <dir> compact\n");
    fprintf(stderr,"       lsmtree <dir> bench <n>\n");
}

int main(int argc,char **argv){
    if(argc<3){ usage(); return 2; }
    const char *dir=argv[1];
    lsm_store_t *s=lsm_open(dir,256);
    if(!s){ fprintf(stderr,"open failed\n"); return 1; }
    if(strcmp(argv[2],"put")==0 && argc==5){
        if(lsm_put(s,argv[3],argv[4],strlen(argv[4]))!=0){ fprintf(stderr,"put failed\n"); lsm_close(s); return 1;}
    } else if(strcmp(argv[2],"get")==0 && argc==4){
        void *v=NULL; size_t vl=0;
        if(lsm_get(s,argv[3],&v,&vl)){ fwrite(v,1,vl,stdout); fputc('\n',stdout); free(v); }
        else { fprintf(stderr,"not found\n"); lsm_close(s); return 1; }
    } else if(strcmp(argv[2],"delete")==0 && argc==4){
        if(lsm_delete(s,argv[3])!=0){ fprintf(stderr,"delete failed\n"); lsm_close(s); return 1;}
    } else if(strcmp(argv[2],"compact")==0){
        if(lsm_compact(s)!=0){ fprintf(stderr,"compact failed\n"); lsm_close(s); return 1;}
    } else if(strcmp(argv[2],"bench")==0 && argc==4){
        lsm_bench_result_t r;
        if(lsm_benchmark(s,strtoull(argv[3],NULL,10),&r)!=0){ fprintf(stderr,"bench failed\n"); lsm_close(s); return 1;}
        printf("inserts=%llu seconds=%.4f ops/sec=%.0f\n",(unsigned long long)r.inserts,r.seconds, r.seconds>0? r.inserts/r.seconds:0);
    } else { usage(); lsm_close(s); return 2; }
    lsm_close(s);
    return 0;
}