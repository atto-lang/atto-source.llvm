/* HOST_ONLY: serialized two-actor, one-slot transfer; not guest transport. */
#include <assert.h>
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
enum phase { EMPTY, OWNED, ESCROW, RETIRING };
struct receipt { uint64_t gen; unsigned actor; enum phase kind; };
struct ledger { pthread_mutex_t mu; uint64_t gen; enum phase phase; unsigned owner; size_t charge[2], mail[2]; void *p; int open[2]; };
static void check(struct ledger *l){
    assert(l->charge[0]+l->charge[1]==(l->p?32u:0u));
    assert(l->charge[0]<=32 && l->charge[1]<=32);
    assert(l->mail[0]+l->mail[1]==(l->phase==ESCROW?1u:0u));
    if(l->p){assert(l->charge[l->owner]==32);assert(l->phase!=EMPTY);}
    else assert(l->phase==EMPTY);
    if(l->phase==ESCROW)assert(l->open[0]&&l->open[1]&&l->mail[1-l->owner]==1);
    if(l->phase==OWNED)assert(l->open[l->owner]);
}
static void lock(struct ledger*l){assert(!pthread_mutex_lock(&l->mu));}
static void unlock(struct ledger*l){check(l);assert(!pthread_mutex_unlock(&l->mu));}
static int match(struct ledger*l,struct receipt r,enum phase kind){return l->p&&r.gen==l->gen&&r.actor==l->owner&&r.kind==kind&&l->phase==kind;}
static int send(struct ledger*l,struct receipt r,struct receipt*out){
    lock(l);int ok=match(l,r,OWNED)&&l->open[1-l->owner]&&l->gen<UINT64_MAX;
    if(ok){l->gen++;l->phase=ESCROW;l->mail[1-l->owner]=1;*out=(struct receipt){l->gen,l->owner,ESCROW};}
    unlock(l);return ok;
}
static int receive(struct ledger*l,struct receipt r,struct receipt*out){
    lock(l);int ok=match(l,r,ESCROW)&&l->open[1-l->owner];
    if(ok){unsigned a=l->owner,b=1-a;l->charge[a]=0;l->charge[b]=32;l->mail[b]=0;l->owner=b;l->phase=OWNED;*out=(struct receipt){l->gen,b,OWNED};}
    unlock(l);return ok;
}
static int cancel(struct ledger*l,struct receipt r,struct receipt*out){
    lock(l);int ok=match(l,r,ESCROW);
    if(ok){l->mail[1-l->owner]=0;l->phase=OWNED;*out=(struct receipt){l->gen,l->owner,OWNED};}
    unlock(l);return ok;
}
static int release(struct ledger*l,struct receipt r){
    lock(l);int ok=match(l,r,OWNED)||match(l,r,RETIRING);
    if(ok){assert(((unsigned char*)l->p)[31]==0xa5);free(l->p);l->p=NULL;l->charge[l->owner]=0;l->phase=EMPTY;}
    unlock(l);return ok;
}
static void stop(struct ledger*l,unsigned a){
    lock(l);l->open[a]=0;
    if(l->phase==ESCROW){l->mail[1-l->owner]=0;l->phase=l->open[l->owner]?OWNED:RETIRING;}
    else if(l->phase==OWNED&&l->owner==a)l->phase=RETIRING;
    unlock(l);
}
struct race { struct ledger*l; struct receipt ticket,out; int ok; };
static void *recv_worker(void*x){struct race*r=x;r->ok=receive(r->l,r->ticket,&r->out);return NULL;}
static void *cancel_worker(void*x){struct race*r=x;r->ok=cancel(r->l,r->ticket,&r->out);return NULL;}
int main(void){
    struct ledger l={.mu=PTHREAD_MUTEX_INITIALIZER};size_t received=0,cancelled=0;
    for(unsigned i=0;i<4096;i++){
        l.open[0]=l.open[1]=1;l.owner=0;l.phase=OWNED;l.gen++;l.charge[0]=32;
        l.p=malloc(32);assert(l.p);memset(l.p,0xa5,32);
        struct receipt old={l.gen,0,OWNED},ticket;
        assert(send(&l,old,&ticket));assert(!release(&l,old));assert(!release(&l,ticket));
        struct race a={.l=&l,.ticket=ticket},b={.l=&l,.ticket=ticket};pthread_t x,y;
        assert(!pthread_create(&x,NULL,recv_worker,&a));assert(!pthread_create(&y,NULL,cancel_worker,&b));
        assert(!pthread_join(x,NULL));assert(!pthread_join(y,NULL));assert(a.ok+b.ok==1);
        struct receipt winner=a.ok?a.out:b.out;received+=a.ok;cancelled+=b.ok;
        assert(!receive(&l,ticket,&old));assert(!cancel(&l,ticket,&old));assert(!release(&l,ticket));
        if(i%2==0){assert(send(&l,winner,&ticket));stop(&l,1-winner.actor);assert(!receive(&l,ticket,&old));assert(!release(&l,winner));winner=(struct receipt){l.gen,l.owner,OWNED};}
        if(i%3==0){stop(&l,winner.actor);assert(!release(&l,winner));winner.kind=RETIRING;}
        assert(release(&l,winner));assert(!release(&l,winner));assert(l.charge[0]+l.charge[1]==0);
    }
    /* Generation exhaustion: release remains legal; send cannot wrap. */
    l.gen=UINT64_MAX;l.open[0]=l.open[1]=1;l.owner=0;l.phase=OWNED;l.charge[0]=32;l.p=malloc(32);assert(l.p);memset(l.p,0xa5,32);
    struct receipt end={l.gen,0,OWNED},out;assert(!send(&l,end,&out));assert(release(&l,end));
    assert(!pthread_mutex_destroy(&l.mu));
    printf("PASS races=4096 received=%zu cancelled=%zu releases=4097 live=0\n",received,cancelled);
}
