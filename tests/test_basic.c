#include "lsmtree.h"
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static void rmrf(const char *d){ char cmd[256]; snprintf(cmd,sizeof cmd,"rm -rf %s",d); system(cmd); }

int main(void){
    const char *dir="/tmp/lsmtree-test";
    rmrf(dir);
    lsm_store_t *s=lsm_open(dir,4);
    assert(s);
    assert(lsm_put(s,"a","1",1)==0);
    assert(lsm_put(s,"b","2",1)==0);
    void *v=NULL; size_t vl=0;
    assert(lsm_get(s,"a",&v,&vl)==1 && vl==1 && ((char*)v)[0]=='1');
    free(v);
    assert(lsm_delete(s,"a")==0);
    v=NULL; assert(lsm_get(s,"a",&v,&vl)==0);
    lsm_close(s);
    s=lsm_open(dir,4);
    v=NULL; assert(lsm_get(s,"b",&v,&vl)==1);
    free(v);
    assert(lsm_get(s,"a",&v,&vl)==0);
    assert(lsm_compact(s)==0);
    v=NULL; assert(lsm_get(s,"b",&v,&vl)==1);
    free(v);
    lsm_close(s);
    rmrf(dir);
    printf("lsmtree tests passed\n");
    return 0;
}