/* Actual native actor worker callbacks; host-only fixed committed decision,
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

extern void atto_actor_finish(void);
static const char *paths[2];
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
static int complete(void){State a=read_state(0),b=read_state(1);return a.value==93&&a.applied==1&&b.value==7&&b.applied==1;}
static void provision(int i){
    sqlite3 *db=open_db(paths[i]);sql(db,"CREATE TABLE actor(slot INTEGER PRIMARY KEY CHECK(slot=1),value INTEGER NOT NULL,applied INTEGER NOT NULL CHECK(applied IN(0,1))) STRICT");
    sql(db,i==0?"INSERT INTO actor VALUES(1,100,0)":"INSERT INTO actor VALUES(1,0,0)");assert(sqlite3_close(db)==SQLITE_OK);
}
void atto_actor_init(int32_t type_id){assert(type_id==0||type_id==1);}
void atto_actor_receive(int32_t type_id,int64_t value,int64_t seq){
    (void)seq;assert(type_id==0||type_id==1);
    if(value!=1)return;
    if(type_id==1){
        pthread_mutex_lock(&pause_lock);entered=1;pthread_cond_broadcast(&pause_cv);
        while(!released)pthread_cond_wait(&pause_cv,&pause_lock);
        pthread_mutex_unlock(&pause_lock);
    }
    sqlite3 *db=open_db(paths[type_id]);sql(db,"BEGIN IMMEDIATE");
    State old=state(db);
    if(!old.applied){sql(db,type_id==0?"UPDATE actor SET value=value-7,applied=1 WHERE slot=1 AND applied=0":"UPDATE actor SET value=value+7,applied=1 WHERE slot=1 AND applied=0");assert(sqlite3_changes(db)==1);}
    State after=state(db);assert(after.applied==1&&after.value==(type_id==0?93:7));
    sql(db,"COMMIT");assert(sqlite3_close(db)==SQLITE_OK);
}
static atto_host_receipt_route_v1 route(int32_t ref,uint64_t id){return (atto_host_receipt_route_v1){.protocol_major=1,.tenant=11,.caller_incarnation=12,.target_actor=(uint32_t)ref,.target_incarnation=((uint32_t)ref)>>16,.association_generation=17,.placement_epoch=15,.message_id=id,.attempt=1};}
static uint64_t send(int32_t ref,int64_t msg,const atto_host_receipt_route_v1 *r){uint64_t ticket=0;assert(atto_host_actor_send_ticket(ref,msg,r,&ticket)==0&&ticket!=0);return ticket;}
static void wait_done(int32_t ref,uint64_t ticket,const atto_host_receipt_route_v1 *r){
    const struct timespec pause={0,1000000L};
    for(unsigned i=0;i<10000;i++){atto_host_ticket_state_v1 s=0;assert(atto_host_actor_ticket_snapshot(ref,ticket,r,&s)==0);if(s==ATTO_TICKET_PROCESSED)return;nanosleep(&pause,NULL);}abort();
}
int main(int argc,char **argv){
    assert(argc==3);paths[0]=argv[1];paths[1]=argv[2];provision(0);provision(1);
    int32_t a=atto_host_actor_spawn_scoped(0,11),b=atto_host_actor_spawn_scoped(1,11);assert(a>0&&b>0);
    atto_host_receipt_route_v1 ar=route(a,1),br=route(b,2);uint64_t ta=send(a,0,&ar);
    wait_done(a,ta,&ar);assert(atto_host_actor_ticket_release(a,ta,&ar)==0);
    expect(0,100,0);assert(!complete()); /* processed does not mean committed */
    ar=route(a,3);ta=send(a,1,&ar);uint64_t tb=send(b,1,&br);
    pthread_mutex_lock(&pause_lock);while(!entered)pthread_cond_wait(&pause_cv,&pause_lock);pthread_mutex_unlock(&pause_lock);
    wait_done(a,ta,&ar);expect(0,93,1);expect(1,0,0);assert(!complete());
    atto_host_ticket_state_v1 s=0;assert(atto_host_actor_ticket_snapshot(b,tb,&br,&s)==0&&s==ATTO_TICKET_STARTED);
    pthread_mutex_lock(&pause_lock);released=1;pthread_cond_broadcast(&pause_cv);pthread_mutex_unlock(&pause_lock);
    wait_done(b,tb,&br);assert(complete());
    assert(atto_host_actor_ticket_release(a,ta,&ar)==0);assert(atto_host_actor_ticket_release(b,tb,&br)==0);
    ar=route(a,4);br=route(b,5);ta=send(a,1,&ar);tb=send(b,1,&br);
    wait_done(a,ta,&ar);wait_done(b,tb,&br);assert(complete());assert(read_state(0).value+read_state(1).value==100);
    assert(atto_host_actor_ticket_release(a,ta,&ar)==0);assert(atto_host_actor_ticket_release(b,tb,&br)==0);
    atto_actor_finish();assert(complete());
    puts("THEATRE_ACTOR_SETTLEMENT_PASS actors=2 independent_stores=2 early_publication_denied=1 retry=2 guest_atto=0");return 0;
}
