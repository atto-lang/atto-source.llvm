/* Host-only historical subscriber roster wire witness; not Atto lowering. */
#include <openssl/evp.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static void require(int ok){if(!ok){fputs("historical roster mismatch\n",stderr);exit(1);}}
static void hash(const void *p,size_t n,unsigned char out[32]){unsigned len=0;require(EVP_Digest(p,n,out,&len,EVP_sha256(),NULL)==1&&len==32);}
static int sign_fixture(unsigned char i,const unsigned char *m,size_t n,unsigned char sig[64],unsigned char pub[32]){
    unsigned char seed[32];memset(seed,i,32);size_t sn=64,pn=32;
    EVP_PKEY *k=EVP_PKEY_new_raw_private_key(EVP_PKEY_ED25519,NULL,seed,32);EVP_MD_CTX *ctx=EVP_MD_CTX_new();
    int ok=k&&ctx&&EVP_PKEY_get_raw_public_key(k,pub,&pn)==1&&pn==32&&EVP_DigestSignInit(ctx,NULL,NULL,NULL,k)==1&&EVP_DigestSign(ctx,sig,&sn,m,n)==1&&sn==64;
    EVP_MD_CTX_free(ctx);EVP_PKEY_free(k);return ok;
}
static int verify_sig(const unsigned char pub[32],const unsigned char *m,size_t n,const unsigned char sig[64]){
    EVP_PKEY *k=EVP_PKEY_new_raw_public_key(EVP_PKEY_ED25519,NULL,pub,32);EVP_MD_CTX *ctx=EVP_MD_CTX_new();
    int ok=k&&ctx&&EVP_DigestVerifyInit(ctx,NULL,NULL,NULL,k)==1&&EVP_DigestVerify(ctx,sig,64,m,n)==1;
    EVP_MD_CTX_free(ctx);EVP_PKEY_free(k);return ok;
}
static const char tag[]="atto-fixture-roster-v1",acktag[]="atto-fixture-roster-ack-v1",scope[]="fixture tenant/group/topic generation";
enum{START=sizeof tag+73,MLEN=START+112,ALEN=sizeof acktag+32+56};
static void u64(unsigned char *p,uint64_t n){for(unsigned i=0;i<8;i++)p[i]=(unsigned char)(n>>(56-i*8));}
static void entry(unsigned char p[56],unsigned char id,uint64_t epoch,const unsigned char pk[32]){memset(p,id,16);u64(p+16,epoch);memcpy(p+24,pk,32);}
static void manifest(unsigned char m[MLEN],uint64_t seq,const char *body,const unsigned char a[56],const unsigned char b[56]){
    memcpy(m,tag,sizeof tag);hash(scope,sizeof scope-1,m+sizeof tag);u64(m+sizeof tag+32,seq);hash(body,strlen(body),m+sizeof tag+40);m[START-1]=2;
    memcpy(m+START,a,56);memcpy(m+START+56,b,56);
}
static int valid(const unsigned char *m,size_t n,const unsigned char sig[64],const char *body,const unsigned char publisher[32]){
    if(n!=MLEN||strlen(body)>1024||!verify_sig(publisher,m,n,sig))return 0;
    unsigned char h[32],s1[8],s2[8],zero[8]={0};hash(scope,sizeof scope-1,h);u64(s1,1);u64(s2,2);
    if(memcmp(m,tag,sizeof tag)||memcmp(m+sizeof tag,h,32)||(memcmp(m+sizeof tag+32,s1,8)&&memcmp(m+sizeof tag+32,s2,8))||m[START-1]!=2)return 0;
    hash(body,strlen(body),h);if(memcmp(m+sizeof tag+40,h,32))return 0;
    for(unsigned i=0;i<2;i++){const unsigned char *e=m+START+i*56;for(unsigned j=0;j<16;j++)if(e[j]!=i+1)return 0;if(!memcmp(e+16,zero,8))return 0;}
    return memcmp(m+START+24,m+START+80,32)!=0;
}
static void ackmsg(unsigned char out[ALEN],const unsigned char m[MLEN],const unsigned char member[56]){
    memcpy(out,acktag,sizeof acktag);hash(m,MLEN,out+sizeof acktag);memcpy(out+sizeof acktag+32,member,56);
}
/* Caller has already authenticated the exact immutable manifest. */
static int ack(const unsigned char m[MLEN],const unsigned char member[56],const unsigned char sig[64]){
    if(memcmp(member,m+START,56)&&memcmp(member,m+START+56,56))return 0;
    unsigned char msg[ALEN];ackmsg(msg,m,member);return verify_sig(member+24,msg,ALEN,sig);
}
int main(void){
    unsigned char pk[4][32],tmp[32],dummy[64],a[56],b[56],a2[56],old[MLEN],fresh[MLEN],os[64],fs[64],as[64],ns[64],msg[ALEN],digest[32];char hex[65];
    for(unsigned i=0;i<4;i++)require(sign_fixture((unsigned char)(i+1),(const unsigned char*)"",0,dummy,pk[i]));
    entry(a,1,1,pk[1]);entry(b,2,1,pk[2]);entry(a2,1,UINT64_C(9007199254740993),pk[3]);
    manifest(old,1,"old event",a,b);manifest(fresh,2,"new event",a2,b);
    require(sign_fixture(1,old,MLEN,os,tmp)&&sign_fixture(1,fresh,MLEN,fs,tmp));hash(old,MLEN,digest);
    for(unsigned i=0;i<32;i++){hex[2*i]="0123456789abcdef"[digest[i]>>4];hex[2*i+1]="0123456789abcdef"[digest[i]&15];}hex[64]=0;
    require(!strcmp(hex,"0b4230cc5769643424087bf3c04de39f0b0385b676ae4534188f9a293365f93d"));
    require(valid(old,MLEN,os,"old event",pk[0])&&valid(fresh,MLEN,fs,"new event",pk[0]));
    ackmsg(msg,old,a);require(sign_fixture(2,msg,ALEN,as,tmp));ackmsg(msg,fresh,a2);require(sign_fixture(4,msg,ALEN,ns,tmp));
    require(ack(old,a,as)&&ack(fresh,a2,ns)&&!ack(old,a2,ns)&&!ack(old,a,ns)&&!ack(fresh,a,as));
    require(!valid(old,MLEN,os,"new event",pk[0])&&!valid(old,MLEN-1,os,"old event",pk[0]));
    for(unsigned i=0;i<4;i++){
        unsigned char bad[MLEN],sig[64];memcpy(bad,old,MLEN);
        if(i==0){memcpy(bad+START,b,56);memcpy(bad+START+56,a,56);}else if(i==1)memcpy(bad+START+56,a,56);else if(i==2)memset(bad+START+16,0,8);else memcpy(bad+START+80,pk[1],32);
        require(sign_fixture(1,bad,MLEN,sig,tmp));require(!valid(bad,MLEN,sig,"old event",pk[0]));
    }
    for(unsigned bit=0;bit<512;bit++){unsigned char bad[64];memcpy(bad,os,64);bad[bit/8]^=(unsigned char)(1u<<(bit%8));require(!valid(old,MLEN,bad,"old event",pk[0]));memcpy(bad,as,64);bad[bit/8]^=(unsigned char)(1u<<(bit%8));require(!ack(old,a,bad));}
    puts("LLVM_HISTORICAL_ROSTER_PASS golden=1 bitflips=1024 malformed_rosters=4 guest_atto=0");return 0;
}
