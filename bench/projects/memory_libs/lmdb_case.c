#include "common.h"
#include <lmdb.h>
static void db_check(int rc,const char *where) {
    if(rc) { fprintf(stderr,"%s: %s (%d)\n",where,mdb_strerror(rc),rc);exit(2); }
}
#define DB(CALL) db_check((CALL),#CALL)
static unsigned permute(unsigned i,unsigned n,unsigned seed) {
    unsigned mask=n-1;
    unsigned x=(i+seed)&mask; x^=x>>7; x=(x*0x85ebca6bu)&mask;
    x^=x>>5; return (x*0x9e3779b1u)&mask;
}
static void pack_key(unsigned char key[4],unsigned x) {
    key[0]=(unsigned char)(x>>24);key[1]=(unsigned char)(x>>16);
    key[2]=(unsigned char)(x>>8);key[3]=(unsigned char)x;
}
static void payload(unsigned char *dst,unsigned x) {
    uint32_t v=x+7;for(int i=0;i<64;i++){v=v*1664525u+1013904223u;dst[i]=(unsigned char)(v>>24);}
}
int main(int argc,char **argv) {
    unsigned n=count_arg(argc,argv); MDB_env *env; MDB_txn *txn;MDB_dbi db;MDB_cursor *cur;
    unsigned char kb[4],value[64],expect[64]; MDB_val k={4,kb}, v={64,value};
    DB(mdb_env_create(&env));DB(mdb_env_set_mapsize(env,(size_t)n*384u+16u*1024u*1024u));
    DB(mdb_env_open(env,argv[2],MDB_NOSYNC|MDB_NOMETASYNC,0600));
    stamp t=now(); DB(mdb_txn_begin(env,NULL,0,&txn));DB(mdb_dbi_open(txn,NULL,0,&db));
    for(unsigned i=0;i<n;i++){unsigned x=permute(i,n,17);pack_key(kb,x);payload(value,x);DB(mdb_put(txn,db,&k,&v,MDB_NOOVERWRITE));}
    DB(mdb_txn_commit(txn)); measure("insert_commit",t);
    DB(mdb_txn_begin(env,NULL,MDB_RDONLY,&txn)); MDB_stat stat;DB(mdb_stat(txn,db,&stat));
    require(stat.ms_entries==n && stat.ms_depth>=2,"B+tree count and depth");
    uint64_t hash=UINT64_C(14695981039346656037);t=now();
    for(unsigned round=0;round<2;round++) for(unsigned i=0;i<n;i++){
        unsigned x=permute(i,n,91+round);pack_key(kb,x); DB(mdb_get(txn,db,&k,&v));payload(expect,x);
        require(v.mv_size==64 && !memcmp(v.mv_data,expect,64),"lookup exact value");
        hash=mix(hash,((const unsigned char*)v.mv_data)[(x+round)&63]);
    }measure("lookup",t);t=now();DB(mdb_cursor_open(txn,db,&cur));
    unsigned seen=0; int rc=mdb_cursor_get(cur,&k,&v,MDB_FIRST);
    while(rc==0){ pack_key(kb,seen);payload(expect,seen);
        require(k.mv_size==4 && !memcmp(k.mv_data,kb,4) && v.mv_size==64 && !memcmp(v.mv_data,expect,64),"sorted scan");
        hash=mix(hash,((const unsigned char*)v.mv_data)[seen&63]);seen++;rc=mdb_cursor_get(cur,&k,&v,MDB_NEXT);
    }
    require(rc==MDB_NOTFOUND && seen==n,"complete cursor walk");
    mdb_cursor_close(cur);mdb_txn_abort(txn);measure("scan",t);
    printf("lmdb n=%u reads=%u scan=%u hash=%016" PRIx64 "\n",n,2*n,seen,hash);
    mdb_dbi_close(env,db);mdb_env_close(env);return 0;
}
