/* Candidate host wire witness, not compiled Atto or a consensus verifier. */
#include <openssl/evp.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

typedef struct { unsigned char id[16]; uint64_t epoch; unsigned char intent[32]; } Part;
typedef struct { unsigned char plan[32]; Part participant; } Prepared;
static void require(int ok){if(!ok){fputs("transaction binding mismatch\n",stderr);exit(1);}}
static int valid_id(const unsigned char id[16]){
    static const unsigned char zero[16]={0};
    return id && memcmp(id,zero,16)!=0;
}
static int compare(const void *a,const void *b){
    const Part *x=a,*y=b;
    return memcmp(x->id,y->id,16);
}
static int canonical(Part out[32],const Part *in,size_t n){
    if(!in||n<1||n>32)return 0;
    memcpy(out,in,n*sizeof *out);qsort(out,n,sizeof *out,compare);
    for(size_t i=0;i<n;i++)
        if(!valid_id(out[i].id)||!out[i].epoch||(i&&compare(&out[i-1],&out[i])==0))return 0;
    return 1;
}
static void bytes(EVP_MD_CTX *h,const void *p,size_t n){require(EVP_DigestUpdate(h,p,n)==1);}
static EVP_MD_CTX *begin(const char *tag,size_t n){
    EVP_MD_CTX *h=EVP_MD_CTX_new();require(h!=NULL);
    require(EVP_DigestInit_ex(h,EVP_sha256(),NULL)==1);bytes(h,tag,n);return h;
}
static void finish(EVP_MD_CTX *h,unsigned char out[32]){
    unsigned n=0;require(EVP_DigestFinal_ex(h,out,&n)==1&&n==32);EVP_MD_CTX_free(h);
}
static int plan(const unsigned char domain[16],const unsigned char tenant[16],const unsigned char tx[16],
                const Part *in,size_t n,unsigned char out[32]){
    Part ordered[32];
    if(!valid_id(domain)||!valid_id(tenant)||!valid_id(tx)||!out||!canonical(ordered,in,n))return 0;
    static const char tag[]="atto-tx-plan-v1";
    EVP_MD_CTX *h=begin(tag,sizeof tag);unsigned char count=(unsigned char)n;
    bytes(h,domain,16);bytes(h,tenant,16);bytes(h,tx,16);bytes(h,&count,1);
    for(size_t i=0;i<n;i++){
        unsigned char epoch[8];
        for(unsigned k=0;k<8;k++)epoch[7-k]=(unsigned char)(ordered[i].epoch>>(k*8));
        bytes(h,ordered[i].id,16);bytes(h,epoch,8);bytes(h,ordered[i].intent,32);
    }
    finish(h,out);return 1;
}
static int decision(const unsigned char digest[32],unsigned char outcome,unsigned char out[32]){
    if(!digest||!out||(outcome!=1&&outcome!=2))return 0;
    static const char tag[]="atto-tx-decision-v1";
    EVP_MD_CTX *h=begin(tag,sizeof tag);bytes(h,digest,32);bytes(h,&outcome,1);finish(h,out);return 1;
}
static int complete(const unsigned char digest[32],const Part *parts,size_t n,const Prepared *in,size_t m){
    Part a[32],b[32],provided[32];
    if(!digest||!in||n!=m||!canonical(a,parts,n))return 0;
    for(size_t i=0;i<m;i++){
        if(memcmp(in[i].plan,digest,32)!=0)return 0;
        provided[i]=in[i].participant;
    }
    if(!canonical(b,provided,m))return 0;
    for(size_t i=0;i<n;i++)
        if(compare(&a[i],&b[i])||a[i].epoch!=b[i].epoch||memcmp(a[i].intent,b[i].intent,32))return 0;
    return 1;
}
static void hex(const unsigned char b[32],char out[65]){
    static const char c[]="0123456789abcdef";
    for(size_t i=0;i<32;i++){out[i*2]=c[b[i]>>4];out[i*2+1]=c[b[i]&15];}out[64]=0;
}
int main(void){
    Part p[3]={0};Prepared receipts[3]={0};
    unsigned char d[16],t[16],x[16],h[32],other[32];char s[65];
    memset(d,1,16);memset(t,2,16);memset(x,3,16);
    const uint64_t epochs[]={1,UINT64_C(9007199254740993),UINT64_MAX};
    for(unsigned i=0;i<3;i++){
        memset(p[i].id,(int)i+1,16);p[i].epoch=epochs[i];memset(p[i].intent,(int)i+11,32);
    }
    require(plan(d,t,x,p,3,h));hex(h,s);
    require(strcmp(s,"a9dc0d8a7463981817c6c1a8a82dd9c0f3640c02d3ab33fe6aa8c83f6534ecb2")==0);
    require(decision(h,1,other));hex(other,s);
    require(strcmp(s,"6be96314ee73f01db5dab9a80ce3e01fda51d1866e7591f4a07eb530a3adfd1d")==0);
    require(decision(h,2,other));hex(other,s);
    require(strcmp(s,"99ba34bb2057b86135ec71e402405495134979933f0ff6628e53b914c358fca2")==0);
    for(size_t i=0;i<3;i++){memcpy(receipts[i].plan,h,32);receipts[i].participant=p[i];}
    for(unsigned mask=0;mask<8;mask++){
        Prepared selected[3];size_t count=0;
        for(unsigned i=0;i<3;i++)if(mask&(1u<<i))selected[count++]=receipts[i];
        require(complete(h,p,3,selected,count)==(mask==7));
    }
    Part reversed[]={p[2],p[1],p[0]};
    require(plan(d,t,x,reversed,3,other)&&memcmp(h,other,32)==0);
    memset(x,4,16);require(plan(d,t,x,p,3,other)&&memcmp(h,other,32)!=0);
    Prepared bad[]={receipts[0],receipts[1],receipts[2]};
    memcpy(bad[0].plan,other,32);require(!complete(h,p,3,bad,3));
    bad[0]=receipts[0];bad[1]=receipts[0];require(!complete(h,p,3,bad,3));
    bad[1]=receipts[1];bad[1].participant.epoch--;require(!complete(h,p,3,bad,3));
    require(!plan(d,t,x,p,0,other));require(!plan(d,t,x,p,33,other));
    reversed[0]=reversed[1];require(!plan(d,t,x,reversed,3,other));
    require(!decision(h,0,other));
    hex(h,s);printf("THEATRE_TX_BINDING_HOST_PASS %s prepare_subsets=8 guest_atto=0\n",s);
    return 0;
}
