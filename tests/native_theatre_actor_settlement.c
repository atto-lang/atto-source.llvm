/* Actual native actor worker callbacks; host-only fixed public committed effect certificates,
 * independent SQLite stores, no compiled guest or production coordinator. */
#define _POSIX_C_SOURCE 200809L
#include "../runtime/actor_ticket_v1.h"
#include <sqlite3.h>
#include <assert.h>
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <time.h>
#include <stdlib.h>
#include <string.h>
#include <openssl/evp.h>

extern void atto_actor_finish(void);
static const char *paths[3];
/* Immutable host fixture table, populated before workers start. The scalar
 * mailbox transports a table index, not a production certificate payload. */
static const char *keys[3]={"ed4928c628d1c2c6eae90338905995612959273a5c63f93636c14614ac8737d1","ca93ac1705187071d67b83c7ff0efe8108e8ec4530575d7726879333dbdabe7c","6e7a1cdd29b0b78fd13af4c5598feff4ef2a97166e3ca6f2e4fbfccd80505bf1"};
static const char *proofs[6]={"03f5b72d17a493d5986d203ff65c9d6bda34688645e8ed82734f89dadc063ed1b12d17acfb589819795bc9dfaac4f54509bf79004fda08151dd7a290a11c21d708040836ac21afe341c11953022462e12eaf2bb6bc942d53d4aee80a5213b7c54d518055b021a1695104ef8c8422e63d1b1d16b71fd1859e146a9e0f76047f494303058a02d83153e2eaf4aceb237e99191e5445fef9f98cc59af2e3c7dcdc865f550ad69e383ee1c73d962b7991f1692569e9931780a20b5ac583aeb13ab2bc2dd505","03cd1f49cff4e877fa8f7e52790951aec6c20ad7e5371210abd20e73a9162d4c562bdb824913f0a440a44a92143bae91fba3eabcf1875f69e4c2981e71ef7e9e08043939323f14e07848a1b18875492a8b6712e218cc55ff51e53f846e355dac19d33ac668ae3da729ddaf54b4a329a6eb9d4ed194a1d0197d177658671eb87f7c0505b5f9c3a9a60b1e02e80e22928937cc83e71bdfcfeaba89f6d7602e72b796cbfeece5ee261e3fcc1221f06a89b90b682cdefc506166dd4ec673e93e0fa870840b","039ff6d1a12ec10cf4431bf2752d09895e40c6048f20325eb3143aa3a8fc3c9b5c77d81d72445c0a281dd2697a046bcde7239d5772dddf10cdb32cfe7a85031603040151521f98fb8c3a623faaa02f4ae869b2f18adc359fcd6b246d7bb52333591c58d514fde87083d247e7ef496182c620836b9681e53ce7b66db9f3268ff4a10805d8b4266784ceed879561d691c791eb53182c9bff3e3f0eb0fa3ca057acecc876c321aaed30f0d6eb2c86ede127877dfb436c4d41776baade18783f688f672a06","",NULL,NULL};
static char corrupt[391],duplicate[391];
static int nibble(char c){if(c>='0'&&c<='9')return c-'0';if(c>='a'&&c<='f')return c-'a'+10;return -1;}
static int unhex(const char *s,unsigned char *out,size_t n){
    if(strlen(s)!=2*n)return 0;
    for(size_t i=0;i<n;i++){int a=nibble(s[2*i]),b=nibble(s[2*i+1]);if(a<0||b<0)return 0;out[i]=(unsigned char)(16*a+b);}return 1;
}
static void put64(unsigned char *b,uint64_t v){for(unsigned i=0;i<8;i++)b[i]=(unsigned char)(v>>(56-8*i));}
static int certified(int resource,int64_t delta,int64_t index){
    if(index<0||index>=6||resource<1||resource>3)return 0;
    unsigned char proof[195];if(!unhex(proofs[index],proof,sizeof proof))return 0;
    unsigned seen=0;
    for(size_t offset=0;offset<sizeof proof;offset+=65){
        unsigned id=proof[offset];if(id<3||id>5||(seen&(1u<<id)))return 0;seen|=1u<<id;
        unsigned char msg[115],key[32];static const char tag[]="atto-committed-effect-fixture-v1";
        size_t n=sizeof tag;memcpy(msg,tag,n);memset(msg+n,7,16);n+=16;
        assert(unhex("ff4859c23330a3cca4d8ad50591d85d308569547a148a030bbb3edc19355ee5d",msg+n,32));n+=32;
        memset(msg+n,resource,16);n+=16;put64(msg+n,1);n+=8;put64(msg+n,(uint64_t)delta);n+=8;msg[n++]=1;msg[n++]=(unsigned char)id;assert(n==sizeof msg);
        assert(unhex(keys[id-3],key,sizeof key));
        EVP_PKEY *k=EVP_PKEY_new_raw_public_key(EVP_PKEY_ED25519,NULL,key,sizeof key);EVP_MD_CTX *ctx=EVP_MD_CTX_new();
        int ok=k&&ctx&&EVP_DigestVerifyInit(ctx,NULL,NULL,NULL,k)==1&&EVP_DigestVerify(ctx,proof+offset+1,64,msg,n)==1;
        EVP_MD_CTX_free(ctx);EVP_PKEY_free(k);if(!ok)return 0;
    }return seen==56;
}
static pthread_mutex_t pause_lock=PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t pause_cv=PTHREAD_COND_INITIALIZER;
static int entered,released;
typedef struct { int value,applied; } State;
static void sql(sqlite3 *db,const char *q){char *err=NULL;int rc=sqlite3_exec(db,q,NULL,NULL,&err);if(rc!=SQLITE_OK){fprintf(stderr,"%s: %s\n",q,err?err:"sqlite");sqlite3_free(err);abort();}}
static sqlite3 *open_db(const char *p){sqlite3 *db=NULL;assert(sqlite3_open(p,&db)==SQLITE_OK);assert(sqlite3_busy_timeout(db,3000)==SQLITE_OK);sql(db,"PRAGMA journal_mode=WAL; PRAGMA synchronous=FULL;");return db;}
static State state(sqlite3 *db){
    sqlite3_stmt *s=NULL;assert(sqlite3_prepare_v2(db,"SELECT value,applied FROM actor WHERE slot=1",-1,&s,NULL)==SQLITE_OK);
    assert(sqlite3_step(s)==SQLITE_ROW);State r={sqlite3_column_int(s,0),sqlite3_column_int(s,1)};
    assert(sqlite3_step(s)==SQLITE_DONE);assert(sqlite3_finalize(s)==SQLITE_OK);return r;
}
static State read_state(int i){sqlite3 *db=open_db(paths[i]);State s=state(db);assert(sqlite3_close(db)==SQLITE_OK);return s;}
static void expect(int i,int value,int applied){State s=read_state(i);assert(s.value==value&&s.applied==applied);}
static int complete(void){State a=read_state(0),b=read_state(1),c=read_state(2);return a.value==93&&a.applied==1&&b.value==7&&b.applied==1&&c.value==0&&c.applied==1;}
static void provision(int i){
    sqlite3 *db=open_db(paths[i]);sql(db,"CREATE TABLE actor(slot INTEGER PRIMARY KEY CHECK(slot=1),value INTEGER NOT NULL,applied INTEGER NOT NULL CHECK(applied IN(0,1))) STRICT");
    sql(db,i==0?"INSERT INTO actor VALUES(1,100,0)":"INSERT INTO actor VALUES(1,0,0)");assert(sqlite3_close(db)==SQLITE_OK);
}
void atto_actor_init(int32_t type_id){assert(type_id>=0&&type_id<3);}
void atto_actor_receive(int32_t type_id,int64_t value,int64_t seq){
    (void)seq;assert(type_id>=0&&type_id<3);
    int delta=type_id==0?-7:type_id==1?7:0;
    if(!certified(type_id+1,delta,value))return;
    if(type_id==1){
        pthread_mutex_lock(&pause_lock);entered=1;pthread_cond_broadcast(&pause_cv);
        while(!released)pthread_cond_wait(&pause_cv,&pause_lock);
        pthread_mutex_unlock(&pause_lock);
    }
    sqlite3 *db=open_db(paths[type_id]);sql(db,"BEGIN IMMEDIATE");
    State old=state(db);
    if(!old.applied){sql(db,type_id==0?"UPDATE actor SET value=value-7,applied=1 WHERE slot=1 AND applied=0":type_id==1?"UPDATE actor SET value=value+7,applied=1 WHERE slot=1 AND applied=0":"UPDATE actor SET applied=1 WHERE slot=1 AND applied=0");assert(sqlite3_changes(db)==1);}
    State after=state(db);assert(after.applied==1&&after.value==(type_id==0?93:type_id==1?7:0));
    sql(db,"COMMIT");assert(sqlite3_close(db)==SQLITE_OK);
}
static atto_host_receipt_route_v1 route(int32_t ref,uint64_t id){return (atto_host_receipt_route_v1){.protocol_major=1,.tenant=11,.caller_incarnation=12,.target_actor=(uint32_t)ref,.target_incarnation=((uint32_t)ref)>>16,.association_generation=17,.placement_epoch=15,.message_id=id,.attempt=1};}
static uint64_t send(int32_t ref,int64_t msg,const atto_host_receipt_route_v1 *r){uint64_t ticket=0;assert(atto_host_actor_send_ticket(ref,msg,r,&ticket)==0&&ticket!=0);return ticket;}
static void wait_done(int32_t ref,uint64_t ticket,const atto_host_receipt_route_v1 *r){
    const struct timespec pause={0,1000000L};
    for(unsigned i=0;i<10000;i++){atto_host_ticket_state_v1 s=0;assert(atto_host_actor_ticket_snapshot(ref,ticket,r,&s)==0);if(s==ATTO_TICKET_PROCESSED)return;nanosleep(&pause,NULL);}abort();
}
int main(int argc,char **argv){
    assert(argc==4);for(int i=0;i<3;i++){paths[i]=argv[i+1];provision(i);}
    memcpy(corrupt,proofs[0],391);corrupt[2]=corrupt[2]=='0'?'1':'0';proofs[4]=corrupt;
    memcpy(duplicate,proofs[0],391);memcpy(duplicate+130,duplicate,130);proofs[5]=duplicate;
    int32_t a=atto_host_actor_spawn_scoped(0,11),b=atto_host_actor_spawn_scoped(1,11),c=atto_host_actor_spawn_scoped(2,11);assert(a>0&&b>0&&c>0);
    const int64_t invalid[]={-1,1,3,4,5};
    for(unsigned i=0;i<5;i++){
        atto_host_receipt_route_v1 r=route(a,10+i);uint64_t t=send(a,invalid[i],&r);
        wait_done(a,t,&r);assert(atto_host_actor_ticket_release(a,t,&r)==0);expect(0,100,0);assert(!complete());
    }
    atto_host_receipt_route_v1 ar=route(a,20),br=route(b,21),cr=route(c,22);uint64_t ta=send(a,0,&ar),tb=send(b,1,&br);
    pthread_mutex_lock(&pause_lock);while(!entered)pthread_cond_wait(&pause_cv,&pause_lock);pthread_mutex_unlock(&pause_lock);
    wait_done(a,ta,&ar);expect(0,93,1);expect(1,0,0);assert(!complete());
    atto_host_ticket_state_v1 s=0;assert(atto_host_actor_ticket_snapshot(b,tb,&br,&s)==0&&s==ATTO_TICKET_STARTED);
    pthread_mutex_lock(&pause_lock);released=1;pthread_cond_broadcast(&pause_cv);pthread_mutex_unlock(&pause_lock);
    wait_done(b,tb,&br);assert(!complete());uint64_t tc=send(c,2,&cr);wait_done(c,tc,&cr);assert(complete());
    assert(atto_host_actor_ticket_release(a,ta,&ar)==0);assert(atto_host_actor_ticket_release(b,tb,&br)==0);assert(atto_host_actor_ticket_release(c,tc,&cr)==0);
    ar=route(a,23);br=route(b,24);cr=route(c,25);ta=send(a,0,&ar);tb=send(b,1,&br);tc=send(c,2,&cr);
    wait_done(a,ta,&ar);wait_done(b,tb,&br);wait_done(c,tc,&cr);assert(complete());assert(read_state(0).value+read_state(1).value+read_state(2).value==100);
    assert(atto_host_actor_ticket_release(a,ta,&ar)==0);assert(atto_host_actor_ticket_release(b,tb,&br)==0);assert(atto_host_actor_ticket_release(c,tc,&cr)==0);
    atto_actor_finish();assert(complete());
    puts("THEATRE_CERTIFIED_ACTOR_SETTLEMENT_PASS actors=3 independent_stores=3 denials=5 retry=3 guest_atto=0");return 0;
}
