/* Compose existing LLVM structural witness with signed receipt checks. */
#define main structural_reference_main
#include "transaction_binding_v1.c"
#undef main
#include "signed_prepare_crypto.h"
typedef struct { Prepared e; unsigned char sig[64]; } Signed;
typedef struct { unsigned char id[16]; uint64_t epoch; unsigned char key[32]; } Enrollment;
static int admit(const unsigned char h[32],const Part p[3],const Signed *rs,size_t n,const Enrollment keys[3]){
    for(size_t i=0;i<3;i++){
        size_t matches=0;for(size_t j=0;j<3;j++)if(!memcmp(keys[j].id,p[i].id,16)&&keys[j].epoch==p[i].epoch)matches++;
        if(matches!=1)return 0;
        for(size_t j=0;j<i;j++)if(!memcmp(keys[j].key,keys[i].key,32))return 0;
    }
    Prepared e[3];if(n!=3)return 0;
    for(size_t i=0;i<n;i++)e[i]=rs[i].e;
    if(!complete(h,p,3,e,n))return 0;
    for(size_t i=0;i<n;i++){
        size_t j=0;while(j<3&&(memcmp(rs[i].e.participant.id,keys[j].id,16)||rs[i].e.participant.epoch!=keys[j].epoch))j++;
        if(j==3)return 0;
        unsigned char m[128];const Part *v=&rs[i].e.participant;
        size_t len=receipt_msg(m,h,v->id,v->epoch,v->intent);
        if(!verify_receipt(keys[j].key,m,len,rs[i].sig))return 0;
    }return 1;
}
int main(void){
    require(structural_reference_main()==0);
    Part p[3]={0};Signed rs[3]={0};unsigned char d[16],t[16],x[16],h[32],foreign[32],m[128];Enrollment keys[3]={0};
    memset(d,1,16);memset(t,2,16);memset(x,3,16);
    const uint64_t epochs[]={1,UINT64_C(9007199254740993),UINT64_MAX};
    for(unsigned i=0;i<3;i++){memset(p[i].id,i+1,16);p[i].epoch=epochs[i];memset(p[i].intent,i+11,32);}
    require(plan(d,t,x,p,3,h));
    for(unsigned i=0;i<3;i++){
        rs[i].e.participant=p[i];memcpy(rs[i].e.plan,h,32);
        size_t n=receipt_msg(m,h,p[i].id,p[i].epoch,p[i].intent);
        memcpy(keys[i].id,p[i].id,16);keys[i].epoch=p[i].epoch;
        require(sign_receipt((unsigned char)(i+1),m,n,rs[i].sig,keys[i].key)&&golden(rs[i].sig,i));
    }
    for(unsigned mask=0;mask<8;mask++){Signed selected[3];size_t n=0;for(unsigned i=0;i<3;i++)if(mask&(1u<<i))selected[n++]=rs[i];require(admit(h,p,selected,n,keys)==(mask==7));}
    Signed rev[]={rs[2],rs[1],rs[0]};require(admit(h,p,rev,3,keys));
    for(unsigned bit=0;bit<512;bit++){Signed bad[]={rs[0],rs[1],rs[2]};bad[1].sig[bit/8]^=(unsigned char)(1u<<(bit%8));require(!admit(h,p,bad,3,keys));}
    Signed bad[]={rs[0],rs[0],rs[2]};require(!admit(h,p,bad,3,keys));
    memset(x,4,16);require(plan(d,t,x,p,3,foreign));memcpy(bad,rs,sizeof bad);for(unsigned i=0;i<3;i++)memcpy(bad[i].e.plan,foreign,32);require(!admit(foreign,p,bad,3,keys));
    memcpy(bad,rs,sizeof bad);size_t n=receipt_msg(m,h,p[1].id,p[1].epoch,p[1].intent);unsigned char unused[32];require(sign_receipt(1,m,n,bad[1].sig,unused));require(!admit(h,p,bad,3,keys));
    Enrollment wrong[3];memcpy(wrong,keys,sizeof wrong);wrong[1].epoch++;
    require(!admit(h,p,rs,3,wrong));
    memcpy(wrong,keys,sizeof wrong);memcpy(wrong[1].key,wrong[0].key,32);
    require(!admit(h,p,bad,3,wrong)); /* all signatures otherwise valid with aliased key */
    Enrollment shuffled[]={keys[2],keys[0],keys[1]};require(admit(h,p,rs,3,shuffled));
    memcpy(wrong,keys,sizeof wrong);wrong[1]=wrong[0];require(!admit(h,p,rs,3,wrong));
    puts("LLVM_EXACT_ENROLLMENT_PASS epoch=1 alias=1 order=1 duplicate=1 guest_atto=0");
    puts("LLVM_SIGNED_PREPARE_PASS goldens=3 subsets=8 bitflips=512 guest_atto=0");return 0;
}
